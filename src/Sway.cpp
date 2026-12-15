#include "PCH.h"

#include "Sway.h"

#include "Analyze.h"
#include "Settings.h"
#include "Shader.h"
#include "Wind.h"

// How it works
// ------------
// Everything is drawn through BSLightingShader (colour) and BSUtilityShader (depth, shadows). Both
// call SetupGeometry right before a draw and RestoreGeometry right after; those are the only hooks.
//
// * Distant trees (DynDOLOD object LOD): a LOD shape's vertices are read once, a worker thread finds
//   the billboard cards, and the plugin keeps a copy of that shape's vertex buffer. Once per frame a
//   compute pass writes swayed positions into the copy (Windswept's wind maths), and for each draw
//   the shape's renderer data points at the copy.
// * Nearby trees, the nearest few dozen: the same, per tree instance, with every vertex bending by
//   its height above the tree's base in the tree's own model space. Works on any tree mesh because
//   it needs nothing from the mesh but its positions.
// * Every other loaded tree: for the length of its draw, its world transform is leaned around the
//   foot of the tree by the same wind. No memory, no compute.
//
// No shader is replaced, nothing on disk changes, and the original buffers and transforms are put
// back after every draw. The game's own leaf flutter (Tree_Anim) keeps working on top.

namespace Sway
{
	using Microsoft::WRL::ComPtr;

	namespace
	{
		// ---- engine bits ------------------------------------------------------------------------
		constexpr std::uint64_t kFlagSkinned = 1ull << 1;
		constexpr std::uint64_t kFlagEyeReflect = 1ull << 17;
		constexpr std::uint64_t kFlagLODLandscape = 1ull << 33;
		constexpr std::uint64_t kFlagTreeAnim = 1ull << 61;

		// vertex desc: low nibble = stride in dwords, flags from bit 44
		constexpr std::uint64_t kVF_UV = 1ull << 1;
		constexpr std::uint64_t kVF_UV2 = 1ull << 2;
		constexpr std::uint64_t kVF_NORMAL = 1ull << 3;
		constexpr std::uint64_t kVF_TANGENT = 1ull << 4;
		constexpr std::uint64_t kVF_COLORS = 1ull << 5;
		constexpr std::uint64_t kVF_SKINNED = 1ull << 6;
		constexpr std::uint64_t kVF_LANDDATA = 1ull << 7;
		constexpr std::uint64_t kVF_EYEDATA = 1ull << 8;
		constexpr std::uint64_t kVF_INSTANCEDATA = 1ull << 9;

		std::uint64_t RawDesc(const RE::BSGraphics::VertexDesc& a_desc)
		{
			std::uint64_t d;
			std::memcpy(&d, &a_desc, sizeof(d));
			return d;
		}
		std::uint64_t DescFlags(std::uint64_t a_desc) { return (a_desc >> 44) & 0xFFFFF; }
		std::uint32_t DescStride(std::uint64_t a_desc) { return static_cast<std::uint32_t>(a_desc & 0xF) * 4; }
		std::uint32_t DescOffset(std::uint64_t a_desc, std::uint32_t a_attr) { return static_cast<std::uint32_t>((a_desc >> (4 * a_attr + 2)) & 0x3C); }

		// Skyrim SE keeps positions as 4 floats; a stride that only fits 4 halves means half precision.
		bool FullPrecision(std::uint64_t a_desc)
		{
			const auto    f = DescFlags(a_desc);
			std::uint32_t other = 0;
			other += (f & kVF_UV) ? 4 : 0;
			other += (f & kVF_UV2) ? 4 : 0;
			other += (f & kVF_NORMAL) ? 4 : 0;
			other += ((f & kVF_NORMAL) && (f & kVF_TANGENT)) ? 4 : 0;
			other += (f & kVF_COLORS) ? 4 : 0;
			other += (f & kVF_SKINNED) ? 12 : 0;
			other += (f & kVF_EYEDATA) ? 4 : 0;
			const auto stride = DescStride(a_desc);
			return stride != other + 8;
		}

		ID3D11Buffer*           Native(REX::W32::ID3D11Buffer* a_b) { return reinterpret_cast<ID3D11Buffer*>(a_b); }
		REX::W32::ID3D11Buffer* Rex(ID3D11Buffer* a_b) { return reinterpret_cast<REX::W32::ID3D11Buffer*>(a_b); }

		std::string Lower(std::string_view a_s)
		{
			std::string s(a_s);
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}

		float Hash01(std::uint32_t a_v)
		{
			a_v ^= a_v >> 16;
			a_v *= 0x7FEB352Du;
			a_v ^= a_v >> 15;
			a_v *= 0x846CA68Bu;
			a_v ^= a_v >> 16;
			return static_cast<float>(a_v & 0xFFFFFF) / 16777216.0f;
		}

		// ---- small affine maths (row-major 3x4, column vectors, same as NiTransform) ------------
		struct Mat34
		{
			float m[3][4]{};

			static Mat34 From(const RE::NiTransform& a_t)
			{
				Mat34 r;
				const float t[3] = { a_t.translate.x, a_t.translate.y, a_t.translate.z };
				for (int i = 0; i < 3; ++i) {
					for (int j = 0; j < 3; ++j) {
						r.m[i][j] = a_t.rotate.entry[i][j] * a_t.scale;
					}
					r.m[i][3] = t[i];
				}
				return r;
			}
			static Mat34 InverseOf(const RE::NiTransform& a_t)
			{
				Mat34       r;
				const float is = a_t.scale > 1e-8f ? 1.0f / a_t.scale : 1.0f;
				const float t[3] = { a_t.translate.x, a_t.translate.y, a_t.translate.z };
				for (int i = 0; i < 3; ++i) {
					for (int j = 0; j < 3; ++j) {
						r.m[i][j] = a_t.rotate.entry[j][i] * is;
					}
				}
				for (int i = 0; i < 3; ++i) {
					r.m[i][3] = -(r.m[i][0] * t[0] + r.m[i][1] * t[1] + r.m[i][2] * t[2]);
				}
				return r;
			}
			static Mat34 Identity()
			{
				Mat34 r;
				r.m[0][0] = r.m[1][1] = r.m[2][2] = 1.0f;
				return r;
			}
			Mat34 operator*(const Mat34& b) const
			{
				Mat34 r;
				for (int i = 0; i < 3; ++i) {
					for (int j = 0; j < 4; ++j) {
						r.m[i][j] = m[i][0] * b.m[0][j] + m[i][1] * b.m[1][j] + m[i][2] * b.m[2][j] + (j == 3 ? m[i][3] : 0.0f);
					}
				}
				return r;
			}
			void Write(float* r0, float* r1, float* r2) const
			{
				std::memcpy(r0, m[0], 16);
				std::memcpy(r1, m[1], 16);
				std::memcpy(r2, m[2], 16);
			}
		};

		// ---- worker -----------------------------------------------------------------------------
		struct Job
		{
			Analyze::Input    in;
			Analyze::Result   out;
			std::atomic<bool> done{ false };
		};

		class Worker
		{
		public:
			void Push(std::shared_ptr<Job> a_job)
			{
				{
					std::lock_guard lk(_m);
					_q.push_back(std::move(a_job));
				}
				_cv.notify_one();
			}

			void Start()
			{
				std::thread t([this] { Loop(); });
				// Below the game's own threads: the analysis can wait a moment, the frame can't.
				SetThreadPriority(t.native_handle(), THREAD_PRIORITY_LOWEST);
				t.detach();  // lives until the process ends
			}

		private:
			void Loop()
			{
				for (;;) {
					std::shared_ptr<Job> job;
					{
						std::unique_lock lk(_m);
						_cv.wait(lk, [this] { return !_q.empty(); });
						job = std::move(_q.front());
						_q.pop_front();
					}
					if (job.use_count() > 1) {  // still wanted
						try {
							job->out = Analyze::Run(job->in);
						} catch (...) {
							job->out = {};
						}
					}
					job->in.shapes = {};  // the vertex data isn't needed any more
					job->done.store(true, std::memory_order_release);
				}
			}

			std::mutex                       _m;
			std::condition_variable          _cv;
			std::deque<std::shared_ptr<Job>> _q;
		};
		Worker g_worker;

		// ---- constant buffers (must match Shader.h) ---------------------------------------------
		struct LodCB
		{
			float         row0[4], row1[4], row2[4];
			float         inv0[4], inv1[4], inv2[4];
			float         cam[4];
			float         windA[4], windB[4], windC[4], windD[4], windE[4];
			std::uint32_t info[4];
		};
		static_assert(sizeof(LodCB) == 208 && sizeof(LodCB) % 16 == 0);  // copied with memcpy; D3D only needs the size

		struct NearCB
		{
			float         tree0[4], tree1[4], tree2[4];
			float         inv0[4], inv1[4], inv2[4];
			float         base[4];
			float         treeA[4];
			float         windA[4], windB[4];
			float         treeB[4];
			std::uint32_t info[4];
		};
		static_assert(sizeof(NearCB) == 192 && sizeof(NearCB) % 16 == 0);

		// ---- per-mesh cache (one per renderer data, shared by every instance of a mesh) ---------
		enum class Kind
		{
			kRejected,
			kLod,
			kTree
		};

		enum class LodState
		{
			kRejected,
			kPending,  // its block is being read back or analysed
			kReady
		};

		struct Group;

		struct Mesh
		{
			Kind                 kind = Kind::kRejected;
			ComPtr<ID3D11Buffer> origVB;  // held so its address can't be reused while cached
			std::uint32_t        stride = 0;
			std::uint32_t        vertexCount = 0;
			std::uint32_t        vbBytes = 0;
			bool                 fullPrec = true;
			bool                 skinned = false;
			bool                 loggedSkin = false;
			std::uint32_t        colorOffset = 0;  // 0 = no vertex colours
			std::uint64_t        lastSeen = 0;

			// LOD
			LodState                          lod = LodState::kRejected;
			Group*                            group = nullptr;  // while kPending
			ComPtr<ID3D11Buffer>              swayVB;
			ComPtr<ID3D11UnorderedAccessView> uav;
			ComPtr<ID3D11Buffer>              movers;
			ComPtr<ID3D11ShaderResourceView>  moverSRV;
			ComPtr<ID3D11ShaderResourceView>  treeSRV;  // the block's tree table, shared
			std::uint32_t                     moverCount = 0;
			std::uint32_t                     trees = 0, trunks = 0;  // stats, counted on one shape of each block
			RE::NiTransform                   world;
			float                             dist = 0.0f;   // camera to the nearest point of the shape
			std::uint32_t                     interval = 1;  // recompute every this many frames
			std::uint64_t                     lastDrawn = 0, listedFrame = 0, dispatchedFrame = 0;
			std::uint64_t                     lastCB = 0;  // hash of the last dispatch's inputs: the same inputs need no new one
			float                             fade = 0.0f;  // 0..1 after it became ready
			bool                              haveCB = false;

			// tree: untouched copy of the vertices for the compute pass to read
			ComPtr<ID3D11Buffer>             rest;
			ComPtr<ID3D11ShaderResourceView> restSRV;

			// tree: the mesh's real extent in its own local space, measured once from the vertices.
			// Form bounds (OBND) can't be trusted: mesh replacers often keep the vanilla bounds.
			enum class Measure : std::uint8_t { kNone, kPending, kDone, kFailed } measure = Measure::kNone;
			ComPtr<ID3D11Buffer> measureStaging;
			std::uint64_t        measureSince = 0;
			float                lmin[3]{}, lmax[3]{};
			// the same, per height slice (local z): is there a narrow trunk at the bottom?
			std::vector<Analyze::ZBox> slices;
		};

		// The LOD shapes of one block analysed together: DynDOLOD puts 3D trunks (bark texture) and
		// their crowns (LOD atlas, often in an "objpassthru" shape next to rocks and buildings) in
		// different shapes, so a crown only moves with its trunk when both are in one analysis.
		struct Group
		{
			struct Member
			{
				RE::BSGraphics::TriShape*  rd = nullptr;
				ComPtr<ID3D11Buffer>       origVB, stagingVB, stagingIB;
				std::uint32_t              stride = 0, vertexCount = 0, indexCount = 0, vbBytes = 0, colorOffset = 0;
				bool                       fullPrec = true, have = false;
				bool                       trusted = false;  // holds only trees (TrustedLod)
				std::vector<std::uint8_t>  bytes;  // read-back vertices, until handed to the analysis
				std::vector<std::uint16_t> indices;
			};
			std::vector<Member>  members;
			bool                 trusted = false;
			float                up[3]{ 0, 0, 1 };
			float                worldScale = 1.0f;
			int                  logIndex = -1;
			std::uint64_t        since = 0;
			std::shared_ptr<Job> job;
			bool                 treesMade = false;
			std::size_t          built = 0;  // members whose GPU buffers exist
			ComPtr<ID3D11ShaderResourceView> treeSRV;
		};

		// A loaded tree's frame: where its foot is, how tall it is, how far away.
		struct TreeFrame
		{
			RE::TESObjectREFR* ref = nullptr;
			RE::NiAVObject*    root = nullptr;
			float              zmin = 0.0f, height = 0.0f;  // tree model space
			float              rootScale = 1.0f;
			float              base[3]{};
			float              rnd = 0.0f;
			float              ampTop = 0.0f;  // world units at the top
			float              dist = 0.0f;
		};

		// One loaded tree reference. Its measured extent is kept across frames; everything that is
		// the same for all its shapes and passes is worked out once per frame, so trunk and leaves
		// always use the same numbers.
		struct TreeState
		{
			// real vertical extent in tree model space, gathered from all its measured shapes
			float                                 zmin = 0.0f, zmax = 0.0f;
			bool                                  any = false;
			std::uint64_t                         firstFrame = 0, seen = 0;
			std::array<const RE::BSGeometry*, 16> folded{};  // shapes whose measured box is in the extent
			std::uint32_t                         foldedCount = 0;
			bool                                  hasSkinned = false;  // skinned shapes can't lean; then none of it does
			const RE::NiAVObject*                 owner = nullptr;     // its 3D: a new one starts the state over
			bool                                  settled = false;     // all its shapes measured: foot and height are final
			std::uint64_t                         settleSince = 0;
			std::uint64_t                         unmeasuredSeen = 0;  // last frame a drawn shape of it wasn't measured yet
			bool                                  groundKnown = false;
			float                                 groundZ = 0.0f;      // the terrain under it, tree model space
			float                                 fade = 0.0f;         // 0..1 after settling, so a new tree eases in
			float                                 slotWeight = 0.0f;   // this frame's bend weight (0 = lean only)
			std::vector<Analyze::ZBox>            boxes;               // while settling: its shapes' slices, tree space
			bool                                  tilted = false;      // a shape isn't upright in it: can't judge its foot
			std::uint32_t                         shapes = 0;          // lit shapes it shows (at settling)
			bool                                  judged = false, notTree = false;  // a rock, cliff or tent: left to the game

			// this frame
			std::uint64_t frame = 0;
			bool          ok = false, slot = false;
			TreeFrame     t;
			bool          leanCur = false, leanPrev = false;
			RE::NiMatrix3 rCur, rPrev;
			RE::NiPoint3  pivot;
		};

		// One loaded tree shape that gets a real bend.
		struct Instance
		{
			RE::BSGraphics::TriShape*         rd = nullptr;
			RE::FormID                        ref = 0;
			ComPtr<ID3D11Buffer>              origVB;
			ComPtr<ID3D11Buffer>              swayVB;
			ComPtr<ID3D11UnorderedAccessView> uav;
			ComPtr<ID3D11ShaderResourceView>  restSRV;
			std::uint32_t                     stride = 0, vertexCount = 0, vbBytes = 0, colorOffset = 0;
			bool                              fullPrec = true;
			std::uint64_t                     lastSeen = 0, dispatchedFrame = 0;
			std::uint64_t                     lastCB = 0;  // hash of the last dispatch's inputs
			bool                              haveCB = false;
			// refreshed once per frame
			Mat34 tree;    // shape local -> tree model space
			Mat34 invDir;  // world direction -> shape local
			float base[3]{};
			float rnd = 0.0f, zmin = 0.0f, height = 1.0f, ampTop = 0.0f, rootScale = 1.0f;
			float motion[2]{};  // world xy: how far the bend's top moved since the last frame
		};

		// A tree in the bend pool. Its weight fades from 0 to 1 when it joins and back when it leaves:
		// the bend is scaled by it and the lean by the rest, so changing pools never pops.
		struct Slot
		{
			float         dist = 0.0f;
			std::uint64_t lastSeen = 0;
			float         weight = 0.0f;
			bool          leaving = false;
		};

		std::unordered_map<RE::BSGraphics::TriShape*, Mesh> g_meshes;

		// Most draws (terrain, rocks, buildings, actors, effects) never sway. Their verdict sits in a
		// 64 KB table that stays in the CPU cache, so the hook answers them with one probe of one
		// cache line instead of a node-based hash-map lookup. A tag is the renderer data's address
		// (48 bits) plus 16 bits of its vertex buffer's, so a reused address is never mistaken for
		// the old mesh. Two tags share a set (one cache line half), so two busy meshes landing on
		// the same set don't keep evicting each other.
		constexpr int                                                 kSkipSetBits = 12;  // 4096 sets x 2 ways x 8 bytes
		alignas(64) std::array<std::uint64_t, std::size_t{ 2 } << kSkipSetBits> g_skip{};

		std::uint64_t SkipTag(const void* a_rd, const void* a_vb)
		{
			auto v = reinterpret_cast<std::uintptr_t>(a_vb) >> 4;
			v *= 0x9E3779B97F4A7C15ull;
			return (reinterpret_cast<std::uintptr_t>(a_rd) & 0xFFFF'FFFF'FFFFull) | (v & 0xFFFF'0000'0000'0000ull);
		}

		std::uint64_t* SkipSet(const void* a_rd)
		{
			auto x = reinterpret_cast<std::uintptr_t>(a_rd) >> 4;
			x *= 0x9E3779B97F4A7C15ull;
			return &g_skip[(x >> (64 - kSkipSetBits)) * 2];
		}

		bool IsSkipped(const void* a_rd, const void* a_vb)
		{
			const auto  tag = SkipTag(a_rd, a_vb);
			const auto* set = SkipSet(a_rd);
			return set[0] == tag || set[1] == tag;
		}

		void MarkSkip(const void* a_rd, const void* a_vb)
		{
			auto* set = SkipSet(a_rd);
			set[1] = set[0];  // the newest goes first, the older one stays as the second way
			set[0] = SkipTag(a_rd, a_vb);
		}

		void ForgetSkip(const void* a_rd)
		{
			auto*      set = SkipSet(a_rd);
			const auto key = reinterpret_cast<std::uintptr_t>(a_rd) & 0xFFFF'FFFF'FFFFull;
			for (int w = 0; w < 2; ++w) {
				if ((set[w] & 0xFFFF'FFFF'FFFFull) == key) {
					set[w] = 0;
				}
			}
		}

		// A mesh the engine freed can come back at the same addresses as a different mesh. Forget 8
		// verdicts per frame (all of them every ~17 s at 60 fps), so a stale one can't last.
		void AgeSkip()
		{
			static std::size_t next = 0;
			for (int k = 0; k < 8; ++k) {
				g_skip[next] = 0;
				next = (next + 1) & (g_skip.size() - 1);
			}
		}
		std::unordered_map<RE::BSGeometry*, Instance>       g_instances;
		std::unordered_map<RE::FormID, Slot>                g_slots;
		std::vector<std::pair<float, RE::FormID>>          g_wanted;  // trees in range without a slot, this frame (reused)
		std::unordered_map<RE::FormID, TreeState>           g_trees;         // per tree reference
		std::unordered_set<RE::FormID>                      g_loggedBounds;  // base forms whose bounds were reported
		std::unordered_set<RE::FormID>                      g_loggedNotTree;  // base forms left to the game: no trunk
		std::unordered_set<RE::FormID>                      g_loggedSkinned;
		std::vector<std::unique_ptr<Group>>                 g_groups;    // LOD blocks being read or analysed
		std::vector<RE::BSGraphics::TriShape*>              g_lodDrawn;  // ready LOD shapes drawn this frame

		// ---- frame state (main thread only) -----------------------------------------------------
		std::atomic<bool> g_active{ false };
		DWORD             g_mainThread = 0;
		std::uint64_t     g_frame = 1;
		int               g_newThisFrame = 0;
		std::uint32_t     g_lastDispatchCount = 0, g_lastSkipped = 0;
		std::uint32_t     g_leaned = 0, g_lastLeaned = 0;
		int               g_catchUps = 0, g_lastCatchUps = 0;  // copies refreshed right before their draw
		float             g_dt = 0.0f;                          // seconds since the last frame (clamped)
		float             g_bendA = 1.0f, g_bendB = 0.0f;       // the bend curve as a line over the height (Analyze::BendLine)

		// CPU cost of the plugin on the main thread, measured only while the menu is open
		std::atomic<std::uint64_t> g_statsAsked{ 0 };
		bool                       g_timing = false;
		std::uint64_t              g_hookTsc = 0;    // time spent in the draw hooks since the last frame, CPU cycles
		double                     g_tscPerMs = 0.0;  // cycle counter rate, measured against QPC
		std::int64_t               g_calQpc = 0;
		std::uint64_t              g_calTsc = 0;
		double                     g_costSum = 0.0, g_costMax = 0.0;
		int                        g_costFrames = 0;
		float                      g_costAvgMs = 0.0f, g_costMaxMs = 0.0f;
		std::size_t                g_sweepBucket = 0;

		std::int64_t Ticks()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}
		double TicksToMs(std::int64_t a_ticks)
		{
			static const double perMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return static_cast<double>(f.QuadPart) / 1000.0;
			}();
			return static_cast<double>(a_ticks) / perMs;
		}
		void EndFrameTiming(std::int64_t a_start)
		{
			if (!g_timing) {
				g_hookTsc = 0;
				return;
			}
			// The hook is timed with the cycle counter (a few ns per read; QPC per draw cost more
			// than the hook itself). Its rate is taken from QPC every half second.
			const auto now = Ticks();
			const auto tsc = __rdtsc();
			if (g_calQpc == 0) {
				g_calQpc = now;
				g_calTsc = tsc;
			} else if (const double span = TicksToMs(now - g_calQpc); span > 500.0) {
				g_tscPerMs = static_cast<double>(tsc - g_calTsc) / span;
				g_calQpc = now;
				g_calTsc = tsc;
			}
			double ms = TicksToMs(now - a_start);
			if (g_tscPerMs > 0.0) {
				ms += static_cast<double>(g_hookTsc) / g_tscPerMs;
			}
			g_hookTsc = 0;
			g_costSum += ms;
			g_costMax = std::max(g_costMax, ms);
			if (++g_costFrames >= 60) {
				g_costAvgMs = static_cast<float>(g_costSum / g_costFrames);
				g_costMaxMs = static_cast<float>(g_costMax);
				g_costSum = g_costMax = 0.0;
				g_costFrames = 0;
			}
		}
		RE::NiPoint3      g_cam;
		bool              g_rebuild = false;
		bool              g_windswept = false;
		const char*       g_idleReason = "starting";
		int               g_loggedLod = 0, g_loggedTree = 0;
		Stats             g_stats;

		// GPU
		bool                        g_gpuTried = false;
		bool                        g_gpuFailed = false;
		ID3D11Device*               g_device = nullptr;
		ID3D11DeviceContext*        g_ctx = nullptr;
		ComPtr<ID3D11ComputeShader> g_csLod, g_csNear;
		ComPtr<ID3D11Buffer>        g_cbLod, g_cbNear;

		// the vertex buffer swap that is live between SetupGeometry and RestoreGeometry
		struct LiveSwap
		{
			RE::BSGraphics::TriShape* rd = nullptr;
			ID3D11Buffer*             orig = nullptr;
			ID3D11Buffer*             sway = nullptr;
		} g_swap;

		void UndoSwap()
		{
			if (g_swap.rd) {
				if (Native(g_swap.rd->vertexBuffer) == g_swap.sway) {
					g_swap.rd->vertexBuffer = Rex(g_swap.orig);
				}
				g_swap = {};
			}
		}

		void Swap(RE::BSGraphics::TriShape* a_rd, ID3D11Buffer* a_orig, ID3D11Buffer* a_sway)
		{
			g_swap = { a_rd, a_orig, a_sway };
			a_rd->vertexBuffer = Rex(a_sway);
		}

		// a world transform leaned for one draw, put back right after SetupGeometry
		struct Lean
		{
			RE::BSGeometry* geom = nullptr;
			RE::NiTransform world, prev;
		};

		// ---- GPU setup --------------------------------------------------------------------------
		bool Compile(const char* a_name, const char* a_body, ComPtr<ID3D11ComputeShader>& a_out)
		{
			std::string src = Shader::kWind;
			src += a_body;
			ComPtr<ID3DBlob> code, errors;
			const HRESULT    hr = D3DCompile(src.data(), src.size(), a_name, nullptr, nullptr, "main", "cs_5_0",
				   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
			if (FAILED(hr)) {
				spdlog::error("{} failed to compile ({:#x}): {}", a_name, static_cast<std::uint32_t>(hr),
					errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message");
				return false;
			}
			if (FAILED(g_device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &a_out))) {
				spdlog::error("CreateComputeShader failed for {}", a_name);
				return false;
			}
			return true;
		}

		bool MakeCB(UINT a_size, ComPtr<ID3D11Buffer>& a_out)
		{
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = a_size;
			d.Usage = D3D11_USAGE_DYNAMIC;
			d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			return SUCCEEDED(g_device->CreateBuffer(&d, nullptr, &a_out));
		}

		bool InitGPU()
		{
			if (g_gpuTried) {
				return !g_gpuFailed;
			}
			g_gpuTried = true;
			g_gpuFailed = true;

			// Through the renderer's runtime data, which CommonLib lays out per runtime (SE/AE/VR), as
			// Community Shaders does.
			auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
			g_device = renderer ? reinterpret_cast<ID3D11Device*>(renderer->GetRuntimeData().forwarder) : nullptr;
			g_ctx = renderer ? reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context) : nullptr;
			if (!g_device || !g_ctx) {
				spdlog::error("no D3D11 device/context; sway is off");
				return false;
			}
			if (g_device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
				spdlog::error("GPU feature level below 11_0; sway is off");
				return false;
			}
			if (!Compile("NelzicTreeSway_Lod.hlsl", Shader::kLod, g_csLod) || !Compile("NelzicTreeSway_Near.hlsl", Shader::kNear, g_csNear)) {
				return false;
			}
			if (!MakeCB(sizeof(LodCB), g_cbLod) || !MakeCB(sizeof(NearCB), g_cbNear)) {
				spdlog::error("constant buffer creation failed");
				return false;
			}
			g_worker.Start();
			g_gpuFailed = false;
			spdlog::info("GPU ready: sway shaders compiled");
			return true;
		}

		// A plain GPU copy of a vertex buffer with the views the compute pass needs.
		bool CopyBuffer(ID3D11Buffer* a_src, UINT a_bytes, bool a_writable, ComPtr<ID3D11Buffer>& a_buf,
			ComPtr<ID3D11UnorderedAccessView>* a_uav, ComPtr<ID3D11ShaderResourceView>* a_srv)
		{
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = a_bytes;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = a_writable ? (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS) : D3D11_BIND_SHADER_RESOURCE;
			d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			if (FAILED(g_device->CreateBuffer(&d, nullptr, &a_buf))) {
				return false;
			}
			if (a_uav) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
				u.Format = DXGI_FORMAT_R32_TYPELESS;
				u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				u.Buffer.NumElements = a_bytes / 4;
				u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				if (FAILED(g_device->CreateUnorderedAccessView(a_buf.Get(), &u, &*a_uav))) {
					a_buf.Reset();
					return false;
				}
			}
			if (a_srv) {
				D3D11_SHADER_RESOURCE_VIEW_DESC s{};
				s.Format = DXGI_FORMAT_R32_TYPELESS;
				s.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
				s.BufferEx.NumElements = a_bytes / 4;
				s.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
				if (FAILED(g_device->CreateShaderResourceView(a_buf.Get(), &s, &*a_srv))) {
					a_buf.Reset();
					return false;
				}
			}
			g_ctx->CopyResource(a_buf.Get(), a_src);
			return true;
		}

		// ---- compute dispatch helpers -------------------------------------------------------------
		// 64-bit FNV-1a of a constant buffer: remembering a hash, not a 192-byte copy, per cached mesh.
		template <class T>
		std::uint64_t HashCB(const T& a_cb)
		{
			std::uint64_t h = 0xCBF29CE484222325ull;
			const auto*   b = reinterpret_cast<const std::uint8_t*>(&a_cb);
			for (std::size_t i = 0; i < sizeof(T); ++i) {
				h = (h ^ b[i]) * 0x100000001B3ull;
			}
			return h;
		}

		const void* ReadVtable(const void* a_obj)
		{
			__try {
				return *static_cast<const void* const*>(a_obj);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return nullptr;
			}
		}

		// A D3D object's vtable lives in a loaded module (d3d11.dll, or a wrapper's dll). Freed memory that was
		// reused holds heap data there instead: calling AddRef on it executes the heap (the 1.0.5 crash).
		bool LooksAlive(const void* a_obj)
		{
			static std::array<const void*, 8> good{};
			static std::size_t                next = 0;
			const void*                       vtbl = a_obj ? ReadVtable(a_obj) : nullptr;
			if (!vtbl) {
				return false;
			}
			if (std::ranges::find(good, vtbl) != good.end()) {
				return true;
			}
			MEMORY_BASIC_INFORMATION mbi{};
			if (!VirtualQuery(vtbl, &mbi, sizeof(mbi)) || mbi.Type != MEM_IMAGE) {
				return false;
			}
			good[next++ % good.size()] = vtbl;
			return true;
		}

		// True once nobody but us holds the object: the engine let the mesh go (it unloaded).
		bool OnlyOurs(IUnknown* a_obj, ULONG a_ours)
		{
			if (!a_obj) {
				return false;
			}
			const ULONG n = a_obj->AddRef();
			a_obj->Release();
			return n - 1 <= a_ours;
		}

		constexpr float kFadeSeconds = 0.6f;  // bend <-> lean crossfade, and new trees and LOD blocks easing in

		template <class T>
		bool Upload(ID3D11Buffer* a_cb, const T& a_data)
		{
			D3D11_MAPPED_SUBRESOURCE map{};
			if (FAILED(g_ctx->Map(a_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
				return false;
			}
			std::memcpy(map.pData, &a_data, sizeof(T));
			g_ctx->Unmap(a_cb, 0);
			return true;
		}

		// The compute and input-assembler state a dispatch touches, saved and put back exactly.
		class CSState
		{
		public:
			void Save()
			{
				if (_saved) {
					return;
				}
				_saved = true;
				g_ctx->CSGetShader(&_cs, nullptr, nullptr);
				g_ctx->CSGetConstantBuffers(0, 1, &_cb);
				g_ctx->CSGetShaderResources(0, 2, _srv);
				g_ctx->CSGetUnorderedAccessViews(0, 1, &_uav);
				g_ctx->IAGetVertexBuffers(0, 1, &_vb, &_stride, &_offset);
			}
			~CSState()
			{
				if (!_saved) {
					return;
				}
				ID3D11UnorderedAccessView* none = nullptr;
				g_ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
				g_ctx->CSSetShader(_cs, nullptr, 0);
				g_ctx->CSSetConstantBuffers(0, 1, &_cb);
				g_ctx->CSSetShaderResources(0, 2, _srv);
				g_ctx->CSSetUnorderedAccessViews(0, 1, &_uav, nullptr);
				// Binding a buffer as a UAV silently drops it from the input assembler. Put slot 0 back
				// exactly as it was, so the renderer's "already bound" shortcut stays true.
				g_ctx->IASetVertexBuffers(0, 1, &_vb, &_stride, &_offset);
				for (IUnknown* p : { static_cast<IUnknown*>(_cs), static_cast<IUnknown*>(_cb), static_cast<IUnknown*>(_srv[0]),
						 static_cast<IUnknown*>(_srv[1]), static_cast<IUnknown*>(_uav), static_cast<IUnknown*>(_vb) }) {
					if (p) {
						p->Release();
					}
				}
			}

		private:
			bool                       _saved = false;
			ID3D11ComputeShader*       _cs = nullptr;
			ID3D11Buffer*              _cb = nullptr;
			ID3D11ShaderResourceView*  _srv[2]{};
			ID3D11UnorderedAccessView* _uav = nullptr;
			ID3D11Buffer*              _vb = nullptr;
			UINT                       _stride = 0, _offset = 0;
		};

		void Run(ID3D11ShaderResourceView* a_srv0, ID3D11ShaderResourceView* a_srv1, ID3D11UnorderedAccessView* a_uav, std::uint32_t a_threads)
		{
			ID3D11ShaderResourceView* srvs[2]{ a_srv0, a_srv1 };
			g_ctx->CSSetShaderResources(0, 2, srvs);
			g_ctx->CSSetUnorderedAccessViews(0, 1, &a_uav, nullptr);
			g_ctx->Dispatch((a_threads + 63) / 64, 1, 1);
		}

		LodCB MakeLodCB(const Mesh& m)
		{
			const auto& cfg = Settings::Get();
			const auto& wind = Wind::Get();
			LodCB       c{};
			Mat34::From(m.world).Write(c.row0, c.row1, c.row2);
			Mat34::InverseOf(m.world).Write(c.inv0, c.inv1, c.inv2);
			c.cam[0] = g_cam.x;
			c.cam[1] = g_cam.y;
			c.cam[2] = g_cam.z;
			c.windA[0] = wind.phase;
			c.windA[1] = wind.wind;
			c.windA[2] = wind.angle;
			c.windA[3] = cfg.amplitude * m.fade;  // a block that just became ready eases in
			c.windB[0] = cfg.bendExponent;
			c.windB[1] = cfg.treeSpread;
			c.windB[2] = cfg.flutter;
			c.windB[3] = cfg.flutterShare;
			c.windC[0] = cfg.flutterSpeed;
			c.windC[1] = wind.gustStrength;
			c.windC[2] = wind.gustRarity;
			c.windD[0] = cfg.minDistance;
			c.windD[1] = cfg.nearScale;
			c.windD[2] = cfg.nearRampEnd;
			c.windE[0] = cfg.billboardSway;
			c.windE[1] = cfg.billboardShake;
			c.windE[2] = cfg.canopySway;
			c.windE[3] = cfg.canopyWobble;
			c.info[0] = m.moverCount;
			c.info[1] = m.stride;
			c.info[2] = m.fullPrec ? 1u : 0u;
			c.info[3] = cfg.debugTint && m.colorOffset ? (m.colorOffset | 0x80000000u) : 0u;
			return c;
		}

		NearCB MakeNearCB(const Instance& inst)
		{
			const auto& cfg = Settings::Get();
			const auto& wind = Wind::Get();
			NearCB      c{};
			inst.tree.Write(c.tree0, c.tree1, c.tree2);
			inst.invDir.Write(c.inv0, c.inv1, c.inv2);
			c.base[0] = inst.base[0];
			c.base[1] = inst.base[1];
			c.base[2] = inst.base[2];
			c.base[3] = inst.rnd;
			c.treeA[0] = inst.zmin;
			c.treeA[1] = inst.height;
			c.treeA[2] = cfg.nearBendExponent;
			c.treeA[3] = inst.ampTop;
			c.windA[0] = wind.phase;
			c.windA[1] = wind.wind;
			c.windA[2] = wind.angle;
			c.windA[3] = cfg.treeSpread;
			c.windB[0] = wind.gustStrength;
			c.windB[1] = wind.gustRarity;
			c.treeB[0] = cfg.trunkStiffness;
			c.treeB[1] = cfg.crownFlex;
			c.treeB[2] = inst.rootScale;
			c.treeB[3] = cfg.crownFlexSpeed;
			c.info[0] = inst.vertexCount;
			c.info[1] = inst.stride;
			c.info[2] = inst.fullPrec ? 1u : 0u;
			c.info[3] = inst.colorOffset | (cfg.debugTint && inst.colorOffset ? 0x80000000u : 0u);
			return c;
		}

		// A copy that is about to be drawn but wasn't refreshed by the last frame's pass (it just came
		// into view, or was just made) is brought up to date right now, before its draw. Drawing it
		// stale, or drawing the original instead, shows a different pose for a frame: a flicker.
		// Budgets per frame, so a fast camera turn can't pile up work in one frame. Near trees get more
		// (a stale pose up close is visible); LOD shapes are big and their stale pose barely shows.
		constexpr int kMaxNearCatchUps = 64;
		constexpr int kMaxLodCatchUps = 6;
		int           g_lodCatchUps = 0;

		bool CatchUp(ID3D11ComputeShader* a_cs, ID3D11Buffer* a_cb, const void* a_data, std::size_t a_size, ID3D11ShaderResourceView* a_srv0,
			ID3D11ShaderResourceView* a_srv1, ID3D11UnorderedAccessView* a_uav, std::uint32_t a_threads)
		{
			if (!a_cs || !a_cb || !a_uav) {
				return false;
			}
			D3D11_MAPPED_SUBRESOURCE map{};
			if (FAILED(g_ctx->Map(a_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
				return false;
			}
			std::memcpy(map.pData, a_data, a_size);
			g_ctx->Unmap(a_cb, 0);
			++g_catchUps;
			CSState state;
			state.Save();
			g_ctx->CSSetShader(a_cs, nullptr, 0);
			g_ctx->CSSetConstantBuffers(0, 1, &a_cb);
			Run(a_srv0, a_srv1, a_uav, a_threads);
			return true;
		}

		bool CatchUpNear(Instance& inst)
		{
			if (g_catchUps >= kMaxNearCatchUps) {
				return false;
			}
			const NearCB c = MakeNearCB(inst);
			if (!CatchUp(g_csNear.Get(), g_cbNear.Get(), &c, sizeof(c), inst.restSRV.Get(), nullptr, inst.uav.Get(), inst.vertexCount)) {
				return false;
			}
			inst.lastCB = HashCB(c);
			inst.haveCB = true;
			inst.dispatchedFrame = g_frame;
			return true;
		}

		bool CatchUpLod(Mesh& m)
		{
			if (g_lodCatchUps >= kMaxLodCatchUps) {
				return false;
			}
			++g_lodCatchUps;
			const LodCB c = MakeLodCB(m);
			if (!CatchUp(g_csLod.Get(), g_cbLod.Get(), &c, sizeof(c), m.moverSRV.Get(), m.treeSRV.Get(), m.uav.Get(), m.moverCount)) {
				return false;
			}
			m.lastCB = HashCB(c);
			m.haveCB = true;
			m.dispatchedFrame = g_frame;
			return true;
		}

		// ---- describing things for the log ------------------------------------------------------
		std::string Chain(RE::NiAVObject* a_obj)
		{
			std::string chain;
			int         depth = 0;
			for (RE::NiAVObject* o = a_obj; o && depth < 6; o = o->parent, ++depth) {
				if (depth) {
					chain += " < ";
				}
				const char* n = o->name.c_str();
				chain += (n && *n) ? n : "(unnamed)";
			}
			return chain;
		}

		std::string Describe(RE::BSGeometry* a_geom, RE::BSShaderProperty* a_prop, std::uint64_t a_desc)
		{
			std::string tex = "?";
			if (auto* lsp = netimmerse_cast<RE::BSLightingShaderProperty*>(a_prop)) {
				auto* mat = static_cast<RE::BSLightingShaderMaterialBase*>(lsp->material);
				if (mat && mat->textureSet) {
					if (const char* p = mat->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse)) {
						tex = p;
					}
				}
			}
			const auto& w = a_geom->world;
			return std::format("'{}' tex='{}' type={} shaderFlags={:#018x} vflags={:#x} stride={} pos=({:.0f},{:.0f},{:.0f}) scale={:.2f}",
				Chain(a_geom), tex, static_cast<int>(a_geom->GetType().underlying()), a_prop->flags.underlying(), DescFlags(a_desc),
				DescStride(a_desc), w.translate.x, w.translate.y, w.translate.z, w.scale);
		}

		// ---- what is a tree ---------------------------------------------------------------------
		// The reference's 3D root: the nearest ancestor whose own user-data field is set. Not
		// GetUserData(): CommonLib's version climbs to the parents itself, so it answers for every
		// shape, and each shape would then count as its own tree root.
		RE::NiAVObject* FindOwner(RE::NiAVObject* a_obj)
		{
			for (int depth = 0; a_obj && depth < 64; a_obj = a_obj->parent, ++depth) {
				if (REL::RelocateMember<RE::TESObjectREFR*>(a_obj, 0x0F8, 0x110)) {
					return a_obj;
				}
			}
			return nullptr;
		}

		bool IsTreeRef(RE::TESObjectREFR* a_ref, std::string* a_why)
		{
			auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
			if (!base) {
				return false;
			}
			const auto& cfg = Settings::Get();
			auto*       model = base->As<RE::TESModel>();
			const auto  path = Lower(model && model->GetModel() ? model->GetModel() : "");
			bool        tree = base->GetFormType() == RE::FormType::Tree;
			if (!tree && cfg.staticsInTreesFolder && base->GetFormType() == RE::FormType::Static) {
				tree = path.find("trees\\") != std::string::npos || path.find("trees/") != std::string::npos;
			}
			if (!tree) {
				return false;
			}
			// Never trees, whatever their form says: some mods make animated cloth, carts and ivy TREE
			// forms to get the game's leaf flutter. Swaying them from their base looks wrong (ivy hangs
			// from walls, carts rock on their wheels).
			auto norm = path;
			std::replace(norm.begin(), norm.end(), '/', '\\');
			const auto slash = norm.find_last_of('\\');
			const auto file = std::string_view(norm).substr(slash == std::string::npos ? 0 : slash + 1);
			for (const char* dir : { "clutter\\", "architecture\\", "furniture\\", "dungeons\\" }) {
				if (norm.starts_with(dir) || norm.find(std::string("\\") + dir) != std::string::npos) {
					return false;
				}
			}
			// meshes\plants\ holds harvestable flora (deathbell, lavender...), which the game makes TREE forms
			if (norm.starts_with("plants\\") || norm.starts_with("meshes\\plants\\")) {
				return false;
			}
			if (file.starts_with("ivy") || file.find("hangingmoss") != std::string_view::npos) {
				return false;
			}
			std::string_view words = cfg.excludeWords;
			while (!words.empty()) {
				const auto comma = words.find(',');
				auto       word = words.substr(0, comma);
				while (!word.empty() && word.front() == ' ') word.remove_prefix(1);
				while (!word.empty() && word.back() == ' ') word.remove_suffix(1);
				if (!word.empty() && path.find(Lower(word)) != std::string::npos) {
					return false;
				}
				words = comma == std::string_view::npos ? std::string_view{} : words.substr(comma + 1);
			}
			if (a_why) {
				*a_why = std::format("{} {:08X} '{}'", base->GetFormType() == RE::FormType::Tree ? "TREE" : "STAT", base->GetFormID(), path);
			}
			return true;
		}

		// ---- LOD intake -------------------------------------------------------------------------
		std::string DiffuseTexture(RE::BSShaderProperty* a_prop)
		{
			if (auto* lsp = netimmerse_cast<RE::BSLightingShaderProperty*>(a_prop)) {
				auto* mat = static_cast<RE::BSLightingShaderMaterialBase*>(lsp->material);
				if (mat && mat->textureSet) {
					if (const char* p = mat->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse)) {
						return p;
					}
				}
			}
			return {};
		}

		// A LOD shape that holds nothing but trees: DynDOLOD's "treepassthru", or any LOD shape whose
		// texture lives in a trees folder (3D tree LOD trunks are drawn with the tree's own bark).
		bool TrustedLod(std::string_view a_lowerName, RE::BSShaderProperty* a_prop)
		{
			if (a_lowerName.find("treepassthru") != std::string_view::npos) {
				return true;
			}
			auto tex = Lower(DiffuseTexture(a_prop));
			std::replace(tex.begin(), tex.end(), '/', '\\');
			return tex.find("\\trees\\") != std::string::npos;
		}

		// The name filter: DynDOLOD's passthru shapes (not grass). Unnamed shapes are looked at too.
		bool LodNameAllowed(std::string_view a_lowerName)
		{
			if (a_lowerName.find("grass") != std::string_view::npos) {
				return false;
			}
			return !Settings::Get().lodPassthruOnly || a_lowerName.empty() || a_lowerName.find("passthru") != std::string_view::npos;
		}

		bool SameWorld(const RE::NiTransform& a, const RE::NiTransform& b)
		{
			if (std::abs(a.scale - b.scale) > 1e-4f * std::max(1.0f, a.scale) || a.translate.GetDistance(b.translate) > 0.5f) {
				return false;
			}
			for (int i = 0; i < 3; ++i) {
				for (int j = 0; j < 3; ++j) {
					if (std::abs(a.rotate.entry[i][j] - b.rotate.entry[i][j]) > 1e-4f) {
						return false;
					}
				}
			}
			return true;
		}

		// Can this geometry be a LOD shape we sway? Fills in its layout if so.
		bool DescribeLodShape(RE::BSGeometry* a_geom, Group::Member& a_out)
		{
			const auto type = a_geom->GetType().underlying();
			if (type != 3 && type != 5 && type != 6 && type != 7 && type != 8) {
				return false;
			}
			auto& grd = a_geom->GetGeometryRuntimeData();
			auto* rd = grd.rendererData;
			auto* prop = grd.shaderProperty.get();
			if (!rd || !rd->vertexBuffer || !rd->indexBuffer || !netimmerse_cast<RE::BSLightingShaderProperty*>(prop)) {
				return false;
			}
			if (prop->flags.underlying() & (kFlagEyeReflect | kFlagLODLandscape | kFlagSkinned | kFlagTreeAnim)) {
				return false;
			}
			const auto desc = RawDesc(rd->vertexDesc);
			if (DescFlags(desc) & (kVF_LANDDATA | kVF_EYEDATA | kVF_INSTANCEDATA | kVF_SKINNED)) {
				return false;
			}
			if (!LooksAlive(Native(rd->vertexBuffer)) || !LooksAlive(Native(rd->indexBuffer))) {
				return false;
			}
			D3D11_BUFFER_DESC vbd{}, ibd{};
			Native(rd->vertexBuffer)->GetDesc(&vbd);
			Native(rd->indexBuffer)->GetDesc(&ibd);
			auto* tri = static_cast<RE::BSTriShape*>(a_geom);
			a_out.rd = rd;
			a_out.origVB = Native(rd->vertexBuffer);
			a_out.stride = DescStride(desc);
			a_out.fullPrec = FullPrecision(desc);
			a_out.colorOffset = (DescFlags(desc) & kVF_COLORS) ? DescOffset(desc, RE::BSGraphics::Vertex::VA_COLOR) : 0;
			a_out.vbBytes = vbd.ByteWidth;
			a_out.vertexCount = std::min<std::uint32_t>(tri->GetTrishapeRuntimeData().vertexCount, a_out.stride ? vbd.ByteWidth / a_out.stride : 0);
			a_out.indexCount = (ibd.ByteWidth / 2) / 3 * 3;
			if (a_out.stride < 12 || a_out.vertexCount < 4 || a_out.indexCount < 6 || (a_out.vbBytes & 3)) {
				return false;
			}
			// The engine's CPU copy, if it kept one (trusted only for the declared triangle count).
			const auto triIdx = std::min<std::uint32_t>(a_out.indexCount, static_cast<std::uint32_t>(tri->GetTrishapeRuntimeData().triangleCount) * 3);
			if (rd->rawVertexData && rd->rawIndexData && triIdx >= 6) {
				a_out.bytes.assign(vbd.ByteWidth, 0);
				std::memcpy(a_out.bytes.data(), rd->rawVertexData, static_cast<std::size_t>(a_out.vertexCount) * a_out.stride);
				a_out.indices.assign(rd->rawIndexData, rd->rawIndexData + triIdx);
				a_out.have = true;
				return true;
			}
			// Otherwise read the GPU buffers back once.
			D3D11_BUFFER_DESC sd{};
			sd.Usage = D3D11_USAGE_STAGING;
			sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			sd.ByteWidth = vbd.ByteWidth;
			if (FAILED(g_device->CreateBuffer(&sd, nullptr, &a_out.stagingVB))) {
				return false;
			}
			sd.ByteWidth = ibd.ByteWidth;
			if (FAILED(g_device->CreateBuffer(&sd, nullptr, &a_out.stagingIB))) {
				a_out.stagingVB.Reset();
				return false;
			}
			g_ctx->CopyResource(a_out.stagingVB.Get(), a_out.origVB.Get());
			g_ctx->CopyResource(a_out.stagingIB.Get(), Native(rd->indexBuffer));
			return true;
		}

		// First sight of a LOD shape: start reading it and every other unclaimed LOD shape of its block,
		// so they are analysed as one. Returns how many shapes are being read.
		int StartLod(RE::BSGeometry* a_geom, RE::BSShaderProperty* a_prop)
		{
			const auto& cfg = Settings::Get();
			const auto  name = Lower(a_geom->name.c_str() ? a_geom->name.c_str() : "");
			if (!LodNameAllowed(name)) {
				return 0;  // mountains, buildings, grass LOD
			}
			auto group = std::make_unique<Group>();
			group->since = g_frame;
			const auto& r = a_geom->world.rotate;
			group->up[0] = r.entry[2][0];
			group->up[1] = r.entry[2][1];
			group->up[2] = r.entry[2][2];
			group->worldScale = a_geom->world.scale;

			std::vector<RE::BSGeometry*> geoms;
			if (Group::Member self; DescribeLodShape(a_geom, self)) {
				self.trusted = TrustedLod(name, a_prop);
				group->members.push_back(std::move(self));
				geoms.push_back(a_geom);
			} else {
				return 0;
			}
			// Whichever shape of the block is drawn first takes the others along, so it doesn't matter
			// whether the trunks or the crowns come first.
			if (a_geom->parent) {
				for (auto& child : a_geom->parent->GetChildren()) {
					auto* g = child ? child->AsGeometry() : nullptr;
					// DynDOLOD splits a block's trees over up to ~20 shapes of 64k vertices; take them all.
					if (!g || g == a_geom || group->members.size() >= 64 || !SameWorld(g->world, a_geom->world)) {
						continue;
					}
					// A shape already claimed (by an earlier group, or seen on its own) keeps its analysis.
					// Taking it over could make two groups keep resetting each other.
					if (auto* grd = g->GetGeometryRuntimeData().rendererData) {
						if (auto known = g_meshes.find(grd); known != g_meshes.end() && known->second.origVB.Get() == Native(grd->vertexBuffer)) {
							continue;
						}
					}
					const auto n = Lower(g->name.c_str() ? g->name.c_str() : "");
					if (!LodNameAllowed(n)) {
						continue;
					}
					Group::Member m;
					if (!DescribeLodShape(g, m) || std::ranges::any_of(group->members, [&](const auto& x) { return x.rd == m.rd; })) {
						continue;
					}
					m.trusted = TrustedLod(n, g->GetGeometryRuntimeData().shaderProperty.get());
					group->members.push_back(std::move(m));
					geoms.push_back(g);
				}
			}

			group->trusted = std::ranges::any_of(group->members, [](const auto& x) { return x.trusted; });
			if (g_loggedLod < cfg.logCandidates) {
				group->logIndex = g_loggedLod++;
				for (std::size_t i = 0; i < geoms.size(); ++i) {
					auto* g = geoms[i];
					spdlog::info("LOD #{}{}{}: {}", group->logIndex, geoms.size() > 1 ? std::format(".{}", i) : "", group->members[i].trusted ? " (trees only)" : "",
						Describe(g, g->GetGeometryRuntimeData().shaderProperty.get(), RawDesc(group->members[i].rd->vertexDesc)));
				}
			}

			// Every member waits for this group. Only unclaimed shapes are members, so this resets nothing
			// but the entry the hook just made for the shape being drawn.
			for (auto& mem : group->members) {
				auto& e = g_meshes[mem.rd];
				e = Mesh{};
				e.kind = Kind::kLod;
				e.lod = LodState::kPending;
				e.group = group.get();
				e.origVB = mem.origVB;
				e.stride = mem.stride;
				e.vertexCount = mem.vertexCount;
				e.vbBytes = mem.vbBytes;
				e.fullPrec = mem.fullPrec;
				e.colorOffset = mem.colorOffset;
				e.lastSeen = g_frame;
			}
			const auto count = static_cast<int>(group->members.size());
			g_groups.push_back(std::move(group));
			return count;
		}

		// Copy one member's read-back buffers once the GPU has them, never waiting for it.
		bool ReadBack(Group::Member& m)
		{
			const UINT               flags = D3D11_MAP_FLAG_DO_NOT_WAIT;
			D3D11_MAPPED_SUBRESOURCE mv{}, mi{};
			if (FAILED(g_ctx->Map(m.stagingVB.Get(), 0, D3D11_MAP_READ, flags, &mv))) {
				return false;
			}
			if (FAILED(g_ctx->Map(m.stagingIB.Get(), 0, D3D11_MAP_READ, flags, &mi))) {
				g_ctx->Unmap(m.stagingVB.Get(), 0);
				return false;
			}
			const auto* vb = static_cast<const std::uint8_t*>(mv.pData);
			m.bytes.assign(vb, vb + m.vbBytes);
			const auto* ib = static_cast<const std::uint16_t*>(mi.pData);
			m.indices.assign(ib, ib + m.indexCount);
			g_ctx->Unmap(m.stagingIB.Get(), 0);
			g_ctx->Unmap(m.stagingVB.Get(), 0);
			m.stagingVB.Reset();
			m.stagingIB.Reset();
			m.have = true;
			return true;
		}

		void SubmitGroup(Group& a_group)
		{
			a_group.job = std::make_shared<Job>();
			auto& in = a_group.job->in;
			for (auto& m : a_group.members) {
				Analyze::Shape sh;
				sh.stride = m.stride;
				sh.vertexCount = m.vertexCount;
				sh.fullPrecision = m.fullPrec;
				sh.trusted = m.trusted;
				// Handed over, not copied: the sway copy is made on the GPU, so the bytes aren't needed again.
				sh.vertices = std::move(m.bytes);
				sh.vertices.resize(static_cast<std::size_t>(m.vertexCount) * m.stride);
				sh.indices = std::move(m.indices);
				in.shapes.push_back(std::move(sh));
			}
			std::copy(std::begin(a_group.up), std::end(a_group.up), in.up);
			in.worldScale = a_group.worldScale;
			const auto& cfg = Settings::Get();
			in.params.minTreeHeight = cfg.minTreeHeight;
			in.params.maxTreeHeight = cfg.maxTreeHeight;
			in.params.maxCardVertices = cfg.maxCardVertices;
			in.params.acceptSingleCards = cfg.acceptSingleCards;
			in.params.singleCardMinAspect = cfg.singleCardMinAspect;
			in.params.referenceTreeHeight = cfg.referenceTreeHeight;
			in.params.maxTreeWidth = cfg.maxTreeWidth;
			g_worker.Push(a_group.job);
		}

		// The member's mesh, if it is still waiting for this group.
		Mesh* Waiting(const Group& a_group, const Group::Member& a_m)
		{
			auto it = g_meshes.find(a_m.rd);
			if (it == g_meshes.end() || it->second.group != &a_group || it->second.origVB.Get() != a_m.origVB.Get()) {
				return nullptr;
			}
			return &it->second;
		}

		void Abandon(Group& a_group)
		{
			for (auto& m : a_group.members) {
				if (auto* e = Waiting(a_group, m)) {
					e->group = nullptr;
					e->lod = LodState::kRejected;
				}
			}
		}

		void LogGroup(const Group& a_group)
		{
			const auto&   res = a_group.job->out;
			std::uint32_t verts = 0;
			for (const auto& m : a_group.members) {
				verts += m.vertexCount;
			}
			spdlog::info("LOD #{}{}: {} shape(s), {} verts, {} components, {} flat cards, {} billboard trees ({} single-card), "
						 "{} 3D trees (by trunk), {} billboard crowns on 3D trunks, {} crowns without a trunk, {} 3D pieces, {} moving verts",
				a_group.logIndex, a_group.trusted ? " (trees only)" : "", a_group.members.size(), verts, res.components, res.cards, res.trees,
				res.singleCardTrees, res.trunks, res.attachedCrowns, res.looseCrowns, res.fieldParts, res.MoverCount());
		}

		// The block's tree table, shared by all its shapes.
		bool MakeTrees(Group& a_group)
		{
			const auto& trees = a_group.job->out.treeInfo;
			if (trees.empty()) {
				return false;
			}
			D3D11_BUFFER_DESC d{};
			d.ByteWidth = static_cast<UINT>(trees.size() * sizeof(Analyze::TreeInfo));
			d.Usage = D3D11_USAGE_IMMUTABLE;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			d.StructureByteStride = sizeof(Analyze::TreeInfo);
			D3D11_SUBRESOURCE_DATA init{ trees.data(), 0, 0 };
			ComPtr<ID3D11Buffer>   buf;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = static_cast<UINT>(trees.size());
			return SUCCEEDED(g_device->CreateBuffer(&d, &init, &buf)) && SUCCEEDED(g_device->CreateShaderResourceView(buf.Get(), &sd, &a_group.treeSRV));
		}

		// Create one member's GPU buffers. It stays pending until the whole block is built.
		void BuildMember(Group& a_group, std::size_t a_i)
		{
			const auto& res = a_group.job->out;
			auto&       m = a_group.members[a_i];
			auto*       e = Waiting(a_group, m);
			if (!e) {
				return;  // gone, or picked up again by a newer group
			}
			static const std::vector<Analyze::Mover> kNone;
			const auto&                              movers = a_i < res.movers.size() ? res.movers[a_i] : kNone;
			if (movers.empty() || !a_group.treeSRV) {
				return;  // nothing of it moves
			}

			D3D11_BUFFER_DESC md{};
			md.ByteWidth = static_cast<UINT>(movers.size() * sizeof(Analyze::Mover));
			md.Usage = D3D11_USAGE_IMMUTABLE;
			md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			md.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			md.StructureByteStride = sizeof(Analyze::Mover);
			D3D11_SUBRESOURCE_DATA minit{ movers.data(), 0, 0 };

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = static_cast<UINT>(movers.size());

			// The sway copy starts as a GPU copy of the engine's own buffer (the debug tint is the shader's).
			if (!CopyBuffer(m.origVB.Get(), m.vbBytes, true, e->swayVB, &e->uav, nullptr) ||
				FAILED(g_device->CreateBuffer(&md, &minit, &e->movers)) ||
				FAILED(g_device->CreateShaderResourceView(e->movers.Get(), &sd, &e->moverSRV))) {
				spdlog::warn("GPU buffers for a LOD shape could not be created; it stays still");
				e->swayVB.Reset();
				e->uav.Reset();
				e->movers.Reset();
				e->moverSRV.Reset();
				return;
			}
			e->treeSRV = a_group.treeSRV;
			e->moverCount = static_cast<std::uint32_t>(movers.size());
			std::vector<Analyze::Mover>().swap(a_group.job->out.movers[a_i]);  // uploaded: free it now, not with the block
		}

		// The whole block starts swaying in the same frame, so a crown never moves without its trunk.
		void FlipGroup(Group& a_group)
		{
			const auto& res = a_group.job->out;
			bool        counted = false;
			for (auto& m : a_group.members) {
				auto* e = Waiting(a_group, m);
				if (!e) {
					continue;
				}
				e->group = nullptr;
				if (!e->moverSRV) {
					e->lod = LodState::kRejected;
					continue;
				}
				if (!counted) {
					counted = true;
					e->trees = res.trees + res.trunks + res.looseCrowns;
					e->trunks = res.trunks;
				}
				e->lod = LodState::kReady;
			}
		}

		// Once per frame: collect read-backs, hand complete blocks to the worker, and build finished
		// ones a couple of shapes per frame (uploads of a few MB each), so loading never hitches.
		void PollGroups()
		{
			int builds = 0;
			for (auto it = g_groups.begin(); it != g_groups.end();) {
				auto& gr = **it;
				bool  done = false;
				if (!gr.job) {
					// Never wait on the GPU (a blocking read-back stalls the frame); just ask again next frame.
					bool all = true;
					for (auto& m : gr.members) {
						if (!m.have && !ReadBack(m)) {
							all = false;
						}
					}
					if (all) {
						SubmitGroup(gr);
					} else if (g_frame - gr.since > 300) {
						spdlog::warn("a LOD read-back never completed; that block stays still");
						Abandon(gr);
						done = true;
					}
				} else if (gr.job->done.load(std::memory_order_acquire)) {
					if (!gr.treesMade) {
						gr.treesMade = true;
						if (gr.logIndex >= 0) {
							LogGroup(gr);
						}
						MakeTrees(gr);
					}
					while (builds < 2 && gr.built < gr.members.size()) {
						BuildMember(gr, gr.built++);
						++builds;
					}
					if (gr.built == gr.members.size()) {
						FlipGroup(gr);
						done = true;
					}
				}
				it = done ? g_groups.erase(it) : it + 1;
			}
		}

		void DrawLod(Mesh& e, RE::BSGeometry* a_geom, RE::BSGraphics::TriShape* a_rd)
		{
			if (e.lod != LodState::kReady) {
				return;
			}
			// Far enough away that sway is under a pixel or two: draw the original and skip its compute.
			const auto& wb = a_geom->worldBound;
			const float d = g_cam.GetDistance(wb.center) - wb.radius;
			if (d > Settings::Get().lodMaxDistance) {
				return;
			}
			e.world = a_geom->world;
			e.dist = std::max(d, 0.0f);
			e.lastDrawn = g_frame;
			if (e.listedFrame != g_frame) {
				e.listedFrame = g_frame;
				e.fade = std::min(1.0f, e.fade + g_dt / kFadeSeconds);
				g_lodDrawn.push_back(a_rd);
			}
			// The copy is current if the compute pass ran for it recently. If not (it just came into
			// view), refresh it now rather than show the unswayed original for a frame.
			// Far away, sway moves well under a pixel per frame: a copy up to half a second old looks the
			// same, so a shape turning back into view needs no catch-up.
			const bool current = e.dispatchedFrame && g_frame - e.dispatchedFrame <= std::max<std::uint64_t>(e.interval + 1, 30);
			if (current || CatchUpLod(e)) {
				Swap(a_rd, e.origVB.Get(), e.swayVB.Get());
			}
		}

		// ---- loaded trees -----------------------------------------------------------------------
		// Foot (world), sway at the top and camera distance, from the tree's vertical extent in model space.
		void FinishTreeFrame(TreeFrame& t, float a_zmin, float a_height)
		{
			const auto& cfg = Settings::Get();
			const auto& rw = t.root->world;
			t.zmin = a_zmin;
			t.height = a_height;
			const RE::NiPoint3 foot{ 0.0f, 0.0f, t.zmin };
			const auto         wf = rw.rotate * foot * rw.scale + rw.translate;
			t.base[0] = wf.x;
			t.base[1] = wf.y;
			t.base[2] = wf.z;
			// Sway grows with height, so tall and short trees bend by about the same angle (up to 4x the
			// reference height; replacer trees can be 5000+ units tall).
			const float worldHeight = t.height * rw.scale;
			t.ampTop = cfg.nearAmplitude * std::clamp(worldHeight / std::max(cfg.nearReferenceHeight, 1.0f), 0.0f, 4.0f);
			// Small plants (flowers, ferns, herbs) sway less than their size alone says: a third as much
			// below ~60 units, easing to full at 300.
			const float k = std::clamp((worldHeight - 60.0f) / 240.0f, 0.0f, 1.0f);
			t.ampTop *= 0.3f + 0.7f * k * k * (3.0f - 2.0f * k);
			t.dist = g_cam.GetDistance(wf);
		}

		bool MakeTreeFrame(RE::NiAVObject* a_owner, TreeFrame& t)
		{
			t.root = a_owner;
			t.ref = a_owner->GetUserData();
			if (!t.ref) {
				return false;
			}
			const auto  bmin = t.ref->GetBoundMin();
			const auto  bmax = t.ref->GetBoundMax();
			const auto& rw = a_owner->world;
			t.rootScale = rw.scale;
			t.zmin = bmin.z;
			t.height = bmax.z - bmin.z;
			if (t.height < 1.0f) {  // no OBND: fall back to the 3D's bounding sphere
				const auto& b = a_owner->worldBound;
				t.zmin = 0.0f;
				t.height = (b.center.z + b.radius - rw.translate.z) / std::max(rw.scale, 1e-3f);
			}
			if (t.height < 1.0f) {
				return false;
			}
			t.rnd = Hash01(t.ref->GetFormID());
			FinishTreeFrame(t, t.zmin, t.height);
			return true;
		}

		// The lean of a whole tree around its foot for one wind state: the rotation that moves its top
		// by the wind's offset. False when it is too small to matter.
		bool ComputeLean(const Wind::State& s, const TreeFrame& t, float a_leanK, RE::NiMatrix3& R)
		{
			const auto& cfg = Settings::Get();
			float       ox, oy;
			Wind::Offset(t.base[0], t.base[1], s.phase + t.rnd * cfg.treeSpread, s, t.ampTop, ox, oy);
			const float g = Wind::Gust(t.base[0], t.base[1], s, t.rnd) * a_leanK;
			ox *= g;
			oy *= g;
			const float len = std::sqrt(ox * ox + oy * oy);
			const float h = t.height * t.rootScale;
			if (len < 1e-3f || h < 1.0f) {
				return false;
			}
			const float ang = std::atan2(len, h);
			const float ax = -oy / len, ay = ox / len;  // cross(up, offset): top moves toward the offset
			const float c = std::cos(ang), sn = std::sin(ang), k = 1.0f - c;
			R.entry[0][0] = c + ax * ax * k;
			R.entry[0][1] = ax * ay * k;
			R.entry[0][2] = ay * sn;
			R.entry[1][0] = ay * ax * k;
			R.entry[1][1] = c + ay * ay * k;
			R.entry[1][2] = -ax * sn;
			R.entry[2][0] = -ay * sn;
			R.entry[2][1] = ax * sn;
			R.entry[2][2] = c;
			return true;
		}

		void RotateAbout(RE::NiTransform& io, const RE::NiMatrix3& R, const RE::NiPoint3& a_pivot)
		{
			io.rotate = R * io.rotate;
			io.translate = a_pivot + R * (io.translate - a_pivot);
		}

		// Motion vectors come from the world vs the previous world transform, so they can't see a bend
		// written into the vertices: TAA and upscalers (DLSS, FSR) then smear the moving crown. Shear the
		// previous transform by how far the bend moved since the last frame, growing with the height
		// along the best line through the bend curve, so the game computes roughly the right motion.
		void BendPrevious(RE::NiTransform& io, const Instance& a_inst)
		{
			const float  k = g_bendA / std::max(a_inst.height, 1.0f);  // per tree-space unit of height
			const float  s = io.scale > 1e-6f ? io.scale : 1.0f;
			const auto&  z = a_inst.tree.m[2];                         // shape local -> tree-space height
			const float  c = k * (z[3] - a_inst.zmin) + g_bendB;
			for (int i = 0; i < 2; ++i) {
				for (int j = 0; j < 3; ++j) {
					io.rotate.entry[i][j] -= a_inst.motion[i] * k * z[j] / s;
				}
			}
			io.translate.x -= a_inst.motion[0] * c;
			io.translate.y -= a_inst.motion[1] * c;
		}

		bool EnsureRest(Mesh& m)
		{
			if (m.restSRV) {
				return true;
			}
			return CopyBuffer(m.origVB.Get(), m.vbBytes, false, m.rest, nullptr, &m.restSRV);
		}

		// Where a tree shape's vertex positions live, as a transform to the world.
		// A plain shape: its world transform. A skinned shape: its vertices are in skin space, which the
		// engine maps to the world through the bones, so use bone 0 times its skin-to-bone transform
		// (exact at the bind pose). Skin space is NOT necessarily the tree's model space: exporters can
		// bake an axis swap (Y-up) and a unit scale into it, and treating it as model space turns the
		// sideways sway into an exaggerated up-and-down bob.
		bool ShapeToWorld(RE::BSGeometry* a_geom, bool a_skinned, RE::NiTransform& a_out)
		{
			if (!a_skinned) {
				a_out = a_geom->world;
				return true;
			}
			auto* skin = a_geom->GetGeometryRuntimeData().skinInstance.get();
			auto* data = skin ? skin->skinData.get() : nullptr;
			if (!skin || !data || !skin->bones) {
				return false;
			}
			// NiSkinData: boneData at +0x50 and the bone count at +0x58 on SE and AE (read directly, the
			// accessor is private in some CommonLib versions).
			const auto* raw = reinterpret_cast<const std::byte*>(data);
			const auto  boneCount = *reinterpret_cast<const std::uint32_t*>(raw + 0x58);
			const auto* boneData = *reinterpret_cast<RE::NiSkinData::BoneData* const*>(raw + 0x50);
			auto*       bone = boneCount ? skin->bones[0] : nullptr;
			if (!bone || !boneData) {
				return false;
			}
			a_out = bone->world * boneData[0].skinToBone;
			return a_out.scale > 1e-6f && std::isfinite(a_out.translate.x);
		}

		// ---- real tree size, from the mesh itself ------------------------------------------------
		void ReadPosition(const Mesh& m, const std::uint8_t* p, float (&v)[3])
		{
			if (m.fullPrec) {
				std::memcpy(v, p, sizeof(v));
			} else {
				std::uint16_t h[3];
				std::memcpy(h, p, sizeof(h));
				for (int k = 0; k < 3; ++k) {
					v[k] = Analyze::HalfToFloat(h[k]);
				}
			}
		}

		void MeasureFrom(Mesh& m, const std::uint8_t* a_vb, std::size_t a_bytes)
		{
			const std::size_t n = m.stride ? std::min<std::size_t>(m.vertexCount, a_bytes / m.stride) : 0;
			float             mn[3] = { FLT_MAX, FLT_MAX, FLT_MAX }, mx[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
			std::size_t       used = 0;
			std::vector<float> pts;
			pts.reserve(n * 3);
			for (std::size_t i = 0; i < n; ++i) {
				const auto* p = a_vb + i * m.stride;
				float       v[3];
				ReadPosition(m, p, v);
				if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) {
					continue;
				}
				for (int k = 0; k < 3; ++k) {
					mn[k] = std::min(mn[k], v[k]);
					mx[k] = std::max(mx[k], v[k]);
				}
				pts.insert(pts.end(), v, v + 3);
				++used;
			}
			if (used < 3) {
				m.measure = Mesh::Measure::kFailed;
				return;
			}
			std::copy(std::begin(mn), std::end(mn), m.lmin);
			std::copy(std::begin(mx), std::end(mx), m.lmax);
			m.slices = Analyze::Slices(pts.data(), used);
			m.measure = Mesh::Measure::kDone;
		}

		// Start measuring a tree mesh: at once from the engine's CPU copy, or with one GPU readback.
		void BeginMeasure(Mesh& m, RE::BSGraphics::TriShape* a_rd, std::uint32_t a_cpuVertices)
		{
			if (m.measure != Mesh::Measure::kNone) {
				return;
			}
			if (a_rd->rawVertexData) {
				// The CPU copy holds the shape's declared vertices, which can be fewer than its GPU buffer has room for.
				MeasureFrom(m, a_rd->rawVertexData, static_cast<std::size_t>(std::min(m.vertexCount, a_cpuVertices)) * m.stride);
				return;
			}
			D3D11_BUFFER_DESC sd{};
			sd.Usage = D3D11_USAGE_STAGING;
			sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			sd.ByteWidth = m.vbBytes;
			if (!m.origVB || FAILED(g_device->CreateBuffer(&sd, nullptr, &m.measureStaging))) {
				m.measure = Mesh::Measure::kFailed;
				return;
			}
			g_ctx->CopyResource(m.measureStaging.Get(), m.origVB.Get());
			m.measure = Mesh::Measure::kPending;
			m.measureSince = g_frame;
		}

		void PollMeasure(Mesh& m)
		{
			if (m.measure != Mesh::Measure::kPending) {
				return;
			}
			// Never wait on the GPU; give up only if it never comes.
			D3D11_MAPPED_SUBRESOURCE map{};
			if (FAILED(g_ctx->Map(m.measureStaging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map))) {
				if (g_frame - m.measureSince > 300) {
					m.measure = Mesh::Measure::kFailed;
					m.measureStaging.Reset();
				}
				return;
			}
			MeasureFrom(m, static_cast<const std::uint8_t*>(map.pData), m.vbBytes);
			g_ctx->Unmap(m.measureStaging.Get(), 0);
			m.measureStaging.Reset();
		}

		// Fold a shape's measured box into its tree's extent (tree model space), once per shape. The
		// extent is used from the next frame on, so all shapes of a tree agree within a frame.
		void FoldExtent(TreeState& ts, const Mesh& m, const RE::BSGeometry* a_geom, const RE::NiTransform& a_shapeToWorld, RE::NiAVObject* a_owner, bool a_extent = true)
		{
			if (m.measure != Mesh::Measure::kDone) {
				return;
			}
			const auto end = ts.folded.begin() + ts.foldedCount;
			if (std::find(ts.folded.begin(), end, a_geom) != end) {
				return;
			}
			const bool  first = ts.foldedCount < ts.folded.size();
			if (first) {
				ts.folded[ts.foldedCount++] = a_geom;
			}
			const Mat34 toTree = Mat34::InverseOf(a_owner->world) * Mat34::From(a_shapeToWorld);
			const auto  corner = [&](int r, float x, float y, float z) { return toTree.m[r][0] * x + toTree.m[r][1] * y + toTree.m[r][2] * z + toTree.m[r][3]; };
			if (first) {
				const float upLen = std::sqrt(toTree.m[0][2] * toTree.m[0][2] + toTree.m[1][2] * toTree.m[1][2] + toTree.m[2][2] * toTree.m[2][2]);
				ts.tilted |= !(toTree.m[2][2] > 0.9f * upLen);  // its slices wouldn't be level in the tree
				for (const auto& b : m.slices) {
					if (ts.boxes.size() >= 1024) {
						break;
					}
					Analyze::ZBox tb{ FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX, FLT_MAX, -FLT_MAX };
					for (int c = 0; c < 8; ++c) {
						const float x = (c & 1) ? b.x1 : b.x0, y = (c & 2) ? b.y1 : b.y0, z = (c & 4) ? b.z1 : b.z0;
						const float tx = corner(0, x, y, z), ty = corner(1, x, y, z), tz = corner(2, x, y, z);
						tb = { std::min(tb.z0, tz), std::max(tb.z1, tz), std::min(tb.x0, tx), std::max(tb.x1, tx), std::min(tb.y0, ty), std::max(tb.y1, ty) };
					}
					ts.boxes.push_back(tb);
				}
			}
			if (!a_extent) {
				return;
			}
			for (int c = 0; c < 8; ++c) {
				const float x = (c & 1) ? m.lmax[0] : m.lmin[0];
				const float y = (c & 2) ? m.lmax[1] : m.lmin[1];
				const float z = (c & 4) ? m.lmax[2] : m.lmin[2];
				const float tz = toTree.m[2][0] * x + toTree.m[2][1] * y + toTree.m[2][2] * z + toTree.m[2][3];
				if (!ts.any) {
					ts.zmin = ts.zmax = tz;
					ts.any = true;
					ts.firstFrame = g_frame;
				} else {
					ts.zmin = std::min(ts.zmin, tz);
					ts.zmax = std::max(ts.zmax, tz);
				}
			}
		}

		// While a tree settles, each shape adds its measured box when it is drawn. Only drawn shapes
		// count: hidden parts (a harvested flower's other state, switched-off nodes) keep stale
		// positions, which made 80-unit mountain flowers measure up to 18760 units tall.
		void FoldDrawn(TreeState& ts, Mesh& m, const RE::BSGeometry* a_geom, const RE::NiTransform& a_shapeToWorld, RE::NiAVObject* a_owner)
		{
			if (ts.settled) {
				if (!ts.judged) {  // still waiting to see all its shapes: their slices only, the extent stays
					PollMeasure(m);
					FoldExtent(ts, m, a_geom, a_shapeToWorld, a_owner, false);
				}
				return;
			}
			if (ts.settleSince == 0) {
				ts.settleSince = g_frame;
			}
			PollMeasure(m);
			if (m.measure == Mesh::Measure::kNone || m.measure == Mesh::Measure::kPending) {
				ts.unmeasuredSeen = g_frame;
			} else if (m.measure == Mesh::Measure::kDone) {
				FoldExtent(ts, m, a_geom, a_shapeToWorld, a_owner);
			}
		}

		// Lit shapes it shows. Its foot is judged only once all of them were seen: a trunk that wasn't
		// drawn yet (off screen while the cell loaded) leaves a crown that looks like a bush.
		std::uint32_t CountShapes(RE::NiAVObject* a_owner)
		{
			std::uint32_t n = 0;
			const bool    skinnedOk = Settings::Get().skinnedTrees;
			RE::BSVisit::TraverseScenegraphGeometries(a_owner, [&](RE::BSGeometry* a_g) {
				auto& grd = a_g->GetGeometryRuntimeData();
				auto* prop = grd.shaderProperty.get();
				bool  shown = grd.rendererData && netimmerse_cast<RE::BSLightingShaderProperty*>(prop) && (skinnedOk || !(prop->flags.underlying() & kFlagSkinned));
				for (RE::NiAVObject* o = a_g; shown && o && o != a_owner; o = o->parent) {
					shown = !o->GetAppCulled();
				}
				n += shown ? 1 : 0;
				return RE::BSVisit::BSVisitControl::kContinue;
			});
			return n;
		}

		// Settled once it has been drawn for two frames with every drawn shape measured (or after half a
		// second): from then on its foot and height never change, so it never jumps while swaying.
		void Settle(TreeState& ts, RE::NiAVObject* a_owner)
		{
			const bool quiet = g_frame - ts.settleSince >= 2 && ts.unmeasuredSeen + 1 < g_frame;
			ts.settled = quiet || g_frame - ts.settleSince > 30;
			if (!ts.settled) {
				return;
			}
			ts.shapes = CountShapes(a_owner);
			// The terrain under it: roots and sunk parts below the ground mustn't be the pivot, or the
			// visible base slides over the ground as the tree leans.
			if (auto* tes = RE::TES::GetSingleton()) {
				const auto& rw = a_owner->world;
				float       h = 0.0f;
				if (tes->GetLandHeight(rw.translate, h) && std::isfinite(h)) {
					const Mat34 inv = Mat34::InverseOf(rw);
					ts.groundZ = inv.m[2][0] * rw.translate.x + inv.m[2][1] * rw.translate.y + inv.m[2][2] * h + inv.m[2][3];
					ts.groundKnown = true;
				}
			}
		}

		constexpr float kMinBendHeight = 400.0f;  // world units

		// Is this tree in the bend pool? Membership only changes once per frame (UpdateSlots), so all
		// passes of a frame (shadows, depth, colour) agree. Trees in range without a slot ask for one.
		Slot* FindSlot(const TreeFrame& t)
		{
			const auto& cfg = Settings::Get();
			const auto  id = t.ref->GetFormID();
			if (auto it = g_slots.find(id); it != g_slots.end()) {
				it->second.dist = t.dist;
				it->second.lastSeen = g_frame;
				return &it->second;
			}
			// The bend pool is for trees: plants under kMinBendHeight lean instead of taking a slot.
			if (cfg.bendTrees > 0 && id != 0 && t.dist <= cfg.bendRange && t.height * t.rootScale >= kMinBendHeight) {
				g_wanted.emplace_back(t.dist, id);  // once per tree and frame (PrepareTree)
			}
			return nullptr;
		}

		// Once per frame: fade slots in and out, and give free slots to the nearest trees that want one.
		// A full pool hands the farthest slot over only to a clearly nearer tree (hysteresis), and the
		// old tree fades its bend out while its lean fades in.
		void UpdateSlots()
		{
			const auto& cfg = Settings::Get();
			const float step = g_dt / kFadeSeconds;
			const int   pool = std::max(cfg.bendTrees, 0);
			int         active = 0;
			for (auto it = g_slots.begin(); it != g_slots.end();) {
				auto& s = it->second;
				if (!s.leaving && s.dist > cfg.bendRange * 1.15f) {
					s.leaving = true;  // walked out of range
				}
				s.weight = s.leaving ? s.weight - step : std::min(1.0f, s.weight + step);
				// Unseen for 5 s: not on screen, nothing to fade.
				if ((s.leaving && s.weight <= 0.0f) || g_frame - s.lastSeen > 300) {
					const auto gone = it->first;
					std::erase_if(g_instances, [&](const auto& kv) { return kv.second.ref == gone; });
					it = g_slots.erase(it);
					continue;
				}
				active += s.leaving ? 0 : 1;
				++it;
			}
			// The pool was made smaller: the farthest go first.
			while (active > pool) {
				auto farthest = g_slots.end();
				for (auto it = g_slots.begin(); it != g_slots.end(); ++it) {
					if (!it->second.leaving && (farthest == g_slots.end() || it->second.dist > farthest->second.dist)) {
						farthest = it;
					}
				}
				farthest->second.leaving = true;
				--active;
			}

			std::sort(g_wanted.begin(), g_wanted.end());
			int admits = 0;
			for (const auto& [d, id] : g_wanted) {
				if (admits >= 4) {
					break;
				}
				if (active >= pool) {
					// Trees not drawn for half a second count as farthest: they are out of view.
					auto  farthest = g_slots.end();
					float farthestD = -1.0f;
					for (auto it = g_slots.begin(); it != g_slots.end(); ++it) {
						const float fd = g_frame - it->second.lastSeen > 30 ? FLT_MAX : it->second.dist;
						if (!it->second.leaving && fd > farthestD) {
							farthestD = fd;
							farthest = it;
						}
					}
					if (farthest == g_slots.end() || d > farthestD * 0.8f) {
						break;  // sorted nearest first: nobody after this one is nearer
					}
					farthest->second.leaving = true;
					--active;
				}
				g_slots[id] = Slot{ d, g_frame, 0.0f, false };
				++active;
				++admits;
			}
			g_wanted.clear();  // keeps its capacity: no allocation next frame
		}

		// Everything about a tree that is the same for all its shapes and passes, once per frame.
		void PrepareTree(TreeState& ts, RE::NiAVObject* a_owner)
		{
			const auto& cfg = Settings::Get();
			ts.frame = g_frame;
			ts.slot = ts.leanCur = ts.leanPrev = false;
			ts.slotWeight = 0.0f;
			auto& t = ts.t;
			ts.ok = MakeTreeFrame(a_owner, t);
			if (!ts.ok) {
				return;
			}
			if (!ts.settled) {
				Settle(ts, a_owner);
			}
			if (ts.settled) {
				ts.fade = std::min(1.0f, ts.fade + g_dt / kFadeSeconds);
			}
			// Once measured, the tree's real foot and height replace its form bounds.
			if (ts.any && ts.zmax - ts.zmin >= 1.0f) {
				const float mHeight = ts.zmax - ts.zmin;
				if (auto* base = t.ref->GetBaseObject(); base && g_loggedBounds.size() < 64 && ts.settled) {
					const bool off = std::abs(mHeight - t.height) > std::max(0.25f * mHeight, 50.0f) || std::abs(ts.zmin - t.zmin) > 0.25f * mHeight;
					if (off && g_loggedBounds.insert(base->GetFormID()).second) {
						auto* model = base->As<RE::TESModel>();
						spdlog::info("tree bounds: {:08X} '{}': form bounds say z {:.0f}..{:.0f}, the mesh is z {:.0f}..{:.0f} - using the mesh",
							base->GetFormID(), model && model->GetModel() ? model->GetModel() : "?", t.zmin, t.zmin + t.height, ts.zmin, ts.zmax);
					}
				}
				// Stand it on the terrain when the terrain cuts through its lower half (roots, sunk trunks).
				float foot = ts.zmin;
				if (ts.groundKnown && ts.groundZ > ts.zmin && ts.groundZ < ts.zmin + 0.5f * mHeight) {
					foot = ts.groundZ;
				}
				FinishTreeFrame(t, foot, ts.zmax - foot);
				// Judged once every shape was seen; never all of them in 10 s: it stays a tree.
				const bool complete = ts.shapes > 0 && ts.foldedCount >= ts.shapes;
				if (ts.settled && !ts.judged && (complete || g_frame - ts.settleSince > 600)) {
					ts.judged = true;
					ts.notTree = complete && !ts.tilted && !Analyze::StandsLikeTree(ts.boxes.data(), ts.boxes.size());
					auto* base = t.ref->GetBaseObject();
					if (ts.notTree && base && g_loggedNotTree.size() < 64 && g_loggedNotTree.insert(base->GetFormID()).second) {
						auto* model = base->As<RE::TESModel>();
						spdlog::info("not a tree: {:08X} '{}' has no trunk (wide all the way down: rock, cliff, tent...) - left to the game",
							base->GetFormID(), model && model->GetModel() ? model->GetModel() : "?");
					}
					std::vector<Analyze::ZBox>().swap(ts.boxes);
				}
			}
			if (ts.notTree) {
				ts.ok = false;  // no bend, no lean; the game's own Tree_Anim flutter stays
				return;
			}
			if (Slot* s = FindSlot(t)) {
				ts.slot = true;
				ts.slotWeight = s->weight;
			}
			if (cfg.tiltOthers && t.dist < cfg.tiltRange && !ts.hasSkinned && ts.fade > 0.0f) {
				// Up close a whole trunk swinging from its foot looks wrong (a real trunk stays still), so
				// nearby trees without a bend of their own lean less. Far off it reads the same as a bend.
				// A tree in the bend pool leans by what its bend doesn't cover yet (or any more).
				const float away = std::clamp((t.dist - cfg.bendRange * 0.6f) / std::max(cfg.bendRange * 0.6f, 1.0f), 0.0f, 1.0f);
				const float leanK = std::lerp(cfg.nearLeanScale, 1.0f, away * away * (3.0f - 2.0f * away)) * (1.0f - ts.slotWeight) * ts.fade;
				if (leanK > 1e-3f) {
					ts.pivot = { t.base[0], t.base[1], t.base[2] };
					ts.leanCur = ComputeLean(Wind::Get(), t, leanK, ts.rCur);
					ts.leanPrev = ComputeLean(Wind::GetPrevious(), t, leanK, ts.rPrev);
				}
			}
		}

		// A tree shape is drawn several times a frame (shadow cascades, depth, colour). Its first draw
		// works out its tree, state and bent copy; the others find them here. Valid for one frame:
		// trees and instances are only ever erased between frames, and a mesh only when its vertex
		// buffer changes, which the check on vb catches.
		struct TreeMemo
		{
			const RE::BSGeometry*           geom = nullptr;
			std::uint64_t                   frame = 0;
			const RE::BSGraphics::TriShape* rd = nullptr;
			const ID3D11Buffer*             vb = nullptr;
			Mesh*                           m = nullptr;
			TreeState*                      ts = nullptr;
			Instance*                       inst = nullptr;
		};
		constexpr int                                           kMemoBits = 12;
		std::array<TreeMemo, std::size_t{ 1 } << kMemoBits> g_memo{};

		TreeMemo& MemoFor(const RE::BSGeometry* a_geom)
		{
			auto x = reinterpret_cast<std::uintptr_t>(a_geom) >> 4;
			x *= 0x9E3779B97F4A7C15ull;
			return g_memo[x >> (64 - kMemoBits)];
		}

		void ApplyTree(const Mesh& m, const TreeState& ts, Instance* a_inst, RE::BSGeometry* a_geom, RE::BSGraphics::TriShape* a_rd, Lean& a_lean);

		void DrawTree(Mesh& m, RE::BSGeometry* a_geom, RE::BSGraphics::TriShape* a_rd, Lean& a_lean)
		{
			const auto& cfg = Settings::Get();
			if (!cfg.nearEnabled) {
				return;
			}
			auto* owner = FindOwner(a_geom);
			auto* ref = owner ? owner->GetUserData() : nullptr;
			if (!ref) {
				return;
			}
			const auto id = ref->GetFormID();
			TreeState  scratch;
			auto&      ts = id ? g_trees[id] : scratch;
			if (ts.owner != owner) {
				ts = {};  // first sight, or the reference got new 3D: start over (and ease in)
				ts.owner = owner;
			}
			ts.seen = g_frame;
			if (m.skinned && !ts.hasSkinned) {
				// A skinned shape follows its bones, not its world transform, so it can't lean. Then the
				// rest of the tree mustn't lean either, or the trunk would sway away from its leaves.
				ts.hasSkinned = true;
				ts.leanCur = ts.leanPrev = false;
			}
			if (ts.hasSkinned) {
				if (auto* base = ref->GetBaseObject(); base && g_loggedSkinned.size() < 32 && g_loggedSkinned.insert(base->GetFormID()).second) {
					auto* model = base->As<RE::TESModel>();
					spdlog::info("tree {:08X} '{}' has skinned shapes: it bends up close, but doesn't lean further away", base->GetFormID(),
						model && model->GetModel() ? model->GetModel() : "?");
				}
			}

			RE::NiTransform shapeToWorld;
			if (!ShapeToWorld(a_geom, m.skinned, shapeToWorld)) {
				return;  // skinned without usable skin data: leave it alone
			}
			if (m.skinned && !m.loggedSkin) {
				m.loggedSkin = true;
				const auto st = Mat34::InverseOf(owner->world) * Mat34::From(shapeToWorld);
				spdlog::info("skinned tree shape '{}': skin->model rows ({:.2f},{:.2f},{:.2f}) ({:.2f},{:.2f},{:.2f}) ({:.2f},{:.2f},{:.2f})",
					Chain(a_geom), st.m[0][0], st.m[0][1], st.m[0][2], st.m[1][0], st.m[1][1], st.m[1][2], st.m[2][0], st.m[2][1], st.m[2][2]);
			}
			FoldDrawn(ts, m, a_geom, shapeToWorld, owner);
			if (ts.frame != g_frame) {
				PrepareTree(ts, owner);
			}
			// The shape's other passes this frame (shadow cascades, depth, colour) reuse all of this.
			auto& memo = MemoFor(a_geom);
			memo = { id ? a_geom : nullptr, g_frame, a_rd, m.origVB.Get(), &m, &ts, nullptr };  // id 0: ts is on the stack
			if (!ts.ok) {
				return;
			}

			Instance* inst = nullptr;
			if (ts.slot) {
				auto it = g_instances.find(a_geom);
				if (it != g_instances.end() && (it->second.rd != a_rd || it->second.ref != id || it->second.origVB.Get() != m.origVB.Get())) {
					g_instances.erase(it);
					it = g_instances.end();
				}
				if (it == g_instances.end() && EnsureRest(m)) {
					Instance fresh;
					fresh.rd = a_rd;
					fresh.ref = id;
					fresh.origVB = m.origVB;
					fresh.restSRV = m.restSRV;
					fresh.stride = m.stride;
					fresh.vertexCount = m.vertexCount;
					fresh.vbBytes = m.vbBytes;
					fresh.colorOffset = m.colorOffset;
					fresh.fullPrec = m.fullPrec;
					if (CopyBuffer(m.origVB.Get(), m.vbBytes, true, fresh.swayVB, &fresh.uav, nullptr)) {
						it = g_instances.emplace(a_geom, std::move(fresh)).first;
					}
				}
				if (it != g_instances.end()) {
					inst = &it->second;
					if (inst->lastSeen != g_frame) {
						const auto& t = ts.t;
						inst->tree = Mat34::InverseOf(owner->world) * Mat34::From(shapeToWorld);
						inst->invDir = Mat34::InverseOf(shapeToWorld);
						std::copy(std::begin(t.base), std::end(t.base), inst->base);
						inst->rnd = t.rnd;
						inst->zmin = t.zmin;
						inst->height = t.height;
						inst->ampTop = t.ampTop * ts.slotWeight * ts.fade;  // fades with the pool weight
						inst->rootScale = t.rootScale;
						// The bend's top, this frame and last (the CPU copy of the near shader's wind).
						const auto& cur = Wind::Get();
						const auto& prev = Wind::GetPrevious();
						float       cx, cy, px, py;
						Wind::Offset(t.base[0], t.base[1], cur.phase + t.rnd * cfg.treeSpread, cur, inst->ampTop, cx, cy);
						Wind::Offset(t.base[0], t.base[1], prev.phase + t.rnd * cfg.treeSpread, prev, inst->ampTop, px, py);
						const float gc = Wind::Gust(t.base[0], t.base[1], cur, t.rnd), gp = Wind::Gust(t.base[0], t.base[1], prev, t.rnd);
						inst->motion[0] = cx * gc - px * gp;
						inst->motion[1] = cy * gc - py * gp;
						inst->lastSeen = g_frame;
					}
				}
			}
			memo.inst = inst;
			ApplyTree(m, ts, inst, a_geom, a_rd, a_lean);
		}

		// What every draw of a tree shape does: put its bent copy in place and lean it.
		void ApplyTree(const Mesh& m, const TreeState& ts, Instance* a_inst, RE::BSGeometry* a_geom, RE::BSGraphics::TriShape* a_rd, Lean& a_lean)
		{
			if (!ts.ok) {
				return;
			}
			bool bent = false;
			if (a_inst) {
				// Refreshed by last frame's pass, or (just came into view, or brand new) right now.
				const bool current = a_inst->dispatchedFrame && g_frame - a_inst->dispatchedFrame <= 2;
				if (current || CatchUpNear(*a_inst)) {
					Swap(a_rd, a_inst->origVB.Get(), a_inst->swayVB.Get());
					bent = true;
				}
			}

			// The lean is weighted by what the bend doesn't cover, so it applies on top of a bent copy too.
			const bool lean = !m.skinned && !ts.hasSkinned && (ts.leanCur || ts.leanPrev);
			const bool motion = bent && !m.skinned && (a_inst->motion[0] != 0.0f || a_inst->motion[1] != 0.0f);
			if (lean || motion) {
				a_lean.geom = a_geom;
				a_lean.world = a_geom->world;
				a_lean.prev = a_geom->previousWorld;
			}
			if (lean) {
				if (ts.leanCur) {
					RotateAbout(a_geom->world, ts.rCur, ts.pivot);
				}
				if (ts.leanPrev) {
					RotateAbout(a_geom->previousWorld, ts.rPrev, ts.pivot);
				}
				++g_leaned;
			}
			if (motion) {
				BendPrevious(a_geom->previousWorld, *a_inst);
			}
		}

		// ---- the hook body ----------------------------------------------------------------------
		void BeforeDraw(RE::BSRenderPass* a_pass, Lean& a_lean)
		{
			// Other threads (the loading screen's) draw too: they must never touch the swap, or a swap the main
			// thread is making can be forgotten and leave a mesh pointing at a copy we later free.
			if (GetCurrentThreadId() != g_mainThread) {
				return;
			}
			UndoSwap();  // in case a RestoreGeometry was ever skipped
			if (!g_active.load(std::memory_order_relaxed) || !a_pass) {
				return;
			}
			auto* geom = a_pass->geometry;
			auto* prop = a_pass->shaderProperty;
			if (!geom || !prop) {
				return;
			}
			auto* rd = geom->GetGeometryRuntimeData().rendererData;
			if (!rd || !rd->vertexBuffer) {
				return;
			}
			auto* curVB = Native(rd->vertexBuffer);
			if (IsSkipped(rd, curVB)) {
				return;  // known to never sway: the common case, answered from the CPU cache
			}
			// A tree shape already drawn this frame (another shadow cascade, depth, colour).
			if (const auto& memo = MemoFor(geom); memo.geom == geom && memo.frame == g_frame && memo.rd == rd && memo.vb == curVB) {
				if (Settings::Get().nearEnabled) {
					ApplyTree(*memo.m, *memo.ts, memo.inst, geom, rd, a_lean);
				}
				return;
			}
			const auto pflags = prop->flags.underlying();
			const auto type = geom->GetType().underlying();
			const auto desc = RawDesc(rd->vertexDesc);
			// TriShape, MeshLODTriShape, LODMultiIndexTriShape, MultiIndexTriShape, SubIndexTriShape
			if ((pflags & (kFlagEyeReflect | kFlagLODLandscape)) || (type != 3 && type != 5 && type != 6 && type != 7 && type != 8) ||
				(DescFlags(desc) & (kVF_LANDDATA | kVF_EYEDATA | kVF_INSTANCEDATA))) {
				MarkSkip(rd, curVB);
				return;
			}

			auto it = g_meshes.find(rd);
			if (it != g_meshes.end() && it->second.origVB.Get() != curVB) {
				g_meshes.erase(it);  // the renderer data was reused for a different mesh
				it = g_meshes.end();
			}
			if (it == g_meshes.end()) {
				if (!InitGPU()) {
					return;
				}
				// Only LOD shapes cost anything to pick up (a readback); everything else is classified at once.
				auto*      owner = FindOwner(geom);
				const bool skinned = (DescFlags(desc) & kVF_SKINNED) || (pflags & kFlagSkinned);
				std::string why;
				if (owner) {
					// Loaded objects that aren't trees (flora, rocks, clutter, actors) are skipped before their
					// vertex buffer is touched or held: a mesh the engine is tearing down crashes on the first touch.
					if (!IsTreeRef(owner->GetUserData(), &why) || (skinned && !Settings::Get().skinnedTrees)) {
						MarkSkip(rd, curVB);
						return;
					}
				} else if (g_newThisFrame >= Settings::Get().maxNewShapesPerFrame) {
					return;
				}
				if (!LooksAlive(curVB)) {
					static int logged = 0;
					if (logged++ < 8) {
						spdlog::warn("shape '{}' has a freed vertex buffer; left alone", Chain(geom));
					}
					MarkSkip(rd, curVB);
					return;
				}
				it = g_meshes.try_emplace(rd).first;
				auto& m = it->second;
				m.origVB = curVB;
				m.lastSeen = g_frame;
				m.stride = DescStride(desc);
				m.fullPrec = FullPrecision(desc);
				m.skinned = skinned;
				m.colorOffset = (DescFlags(desc) & kVF_COLORS) ? DescOffset(desc, RE::BSGraphics::Vertex::VA_COLOR) : 0;
				D3D11_BUFFER_DESC vbd{};
				curVB->GetDesc(&vbd);
				m.vbBytes = vbd.ByteWidth;
				m.vertexCount = m.stride ? vbd.ByteWidth / m.stride : 0;

				if (!netimmerse_cast<RE::BSLightingShaderProperty*>(prop) || m.stride < 12 || (m.vbBytes & 3)) {
					return;  // effects and oddities: never touched
				}
				if (owner) {  // a tree: filtered above
					m.kind = Kind::kTree;
					BeginMeasure(m, rd, static_cast<RE::BSTriShape*>(geom)->GetTrishapeRuntimeData().vertexCount);
					if (g_loggedTree < Settings::Get().logCandidates) {
						++g_loggedTree;
						spdlog::info("tree mesh: {} shape '{}' verts={} stride={} skinned={}", why, Chain(geom), m.vertexCount, m.stride, m.skinned);
					}
				} else if (!m.skinned && !(pflags & kFlagTreeAnim)) {
					g_newThisFrame += StartLod(geom, prop);  // only read-backs count against the budget
				}
				return;
			}

			auto& m = it->second;
			m.lastSeen = g_frame;
			switch (m.kind) {
			case Kind::kLod:
				if (m.lod == LodState::kRejected) {
					MarkSkip(rd, curVB);
				} else {
					DrawLod(m, geom, rd);
				}
				break;
			case Kind::kTree:
				DrawTree(m, geom, rd, a_lean);
				break;
			default:
				MarkSkip(rd, curVB);  // classified as not a tree on its first draw
				break;
			}
		}

		void AfterDraw(RE::BSRenderPass* a_pass)
		{
			if (GetCurrentThreadId() == g_mainThread && g_swap.rd && a_pass && a_pass->geometry && a_pass->geometry->GetGeometryRuntimeData().rendererData == g_swap.rd) {
				UndoSwap();
			}
		}

		// ---- once-per-frame compute -------------------------------------------------------------

		void RunDispatches()
		{
			if (!g_ctx || g_gpuFailed || !g_csLod) {
				return;
			}
			const auto&   cfg = Settings::Get();
			CSState       state;  // saved on the first dispatch, put back when this function returns
			std::uint32_t count = 0, skipped = 0;

			// Distant LOD: only the shapes drawn last frame. Far ones are refreshed less often: their sway
			// is a fraction of a pixel per frame, and nothing reads motion vectors from it.
			const float fullRate = cfg.lodFullRateDistance;
			bool        lodBound = false;
			for (auto* rd : g_lodDrawn) {
				auto found = g_meshes.find(rd);
				if (found == g_meshes.end()) {
					continue;
				}
				auto& m = found->second;
				if (m.kind != Kind::kLod || m.lod != LodState::kReady || g_frame - m.lastDrawn > 2) {
					continue;
				}
				m.interval = (fullRate <= 0.0f || m.dist < fullRate) ? 1u : (m.dist < 2.0f * fullRate ? 2u : 3u);
				if (m.dispatchedFrame && g_frame - m.dispatchedFrame < m.interval) {
					continue;
				}
				const LodCB c = MakeLodCB(m);
				// Same inputs as last time (paused game, menus, still wind): the copy already holds the result.
				const auto h = HashCB(c);
				if (m.haveCB && h == m.lastCB) {
					m.dispatchedFrame = g_frame;
					++skipped;
					continue;
				}
				state.Save();
				if (!lodBound) {
					lodBound = true;
					ID3D11Buffer* cb = g_cbLod.Get();
					g_ctx->CSSetShader(g_csLod.Get(), nullptr, 0);
					g_ctx->CSSetConstantBuffers(0, 1, &cb);
				}
				if (Upload(g_cbLod.Get(), c)) {
					Run(m.moverSRV.Get(), m.treeSRV.Get(), m.uav.Get(), m.moverCount);
					++count;
					m.lastCB = h;
					m.haveCB = true;
					m.dispatchedFrame = g_frame;
				}
			}
			g_lodDrawn.clear();

			// nearby trees with their own bend
			bool nearBound = false;
			for (auto& [geom, inst] : g_instances) {
				if (g_frame - inst.lastSeen > 2) {
					continue;
				}
				const NearCB c = MakeNearCB(inst);
				const auto h = HashCB(c);
				if (inst.haveCB && h == inst.lastCB) {
					inst.dispatchedFrame = g_frame;
					++skipped;
					continue;
				}
				state.Save();
				if (!nearBound) {
					nearBound = true;
					ID3D11Buffer* cb = g_cbNear.Get();
					g_ctx->CSSetShader(g_csNear.Get(), nullptr, 0);
					g_ctx->CSSetConstantBuffers(0, 1, &cb);
				}
				if (Upload(g_cbNear.Get(), c)) {
					Run(inst.restSRV.Get(), nullptr, inst.uav.Get(), inst.vertexCount);
					++count;
					inst.lastCB = h;
					inst.haveCB = true;
					inst.dispatchedFrame = g_frame;
				}
			}
			g_lastDispatchCount = count;
			g_lastSkipped = skipped;
		}

		// ---- draw counter (Debug > Count draws) ------------------------------------------------
		// For a few seconds, every draw through the two hooked shaders is sorted by the target it is
		// drawn into (colour, depth, each shadow cascade) and by what it draws. Costs nothing otherwise.
		enum DrawCat : int
		{
			kCatTree,
			kCatPlant,
			kCatLod,
			kCatOther,
			kCatCount
		};

		struct PassCount
		{
			int                                  shader = 0;  // 0 BSLightingShader, 1 BSUtilityShader
			ID3D11DepthStencilView*              dsv = nullptr;
			bool                                 rtv = false;
			std::string                          label;
			std::array<std::uint64_t, kCatCount> draws{};
			std::array<std::uint64_t, kCatCount> tris{};
		};

		std::atomic<int>                                             g_countRequest{ 0 };  // frames asked for by the menu
		std::atomic<int>                                             g_countFrames{ 0 };   // frames left to count
		std::atomic<bool>                                            g_countBusy{ false };
		int                                                          g_countTotal = 0;
		std::vector<PassCount>                                       g_passes;
		std::vector<ID3D11DepthStencilView*>                         g_targets;  // depth targets in order of first use
		std::uint64_t                                                g_offThread = 0;
		std::unordered_map<RE::BSGraphics::TriShape*, std::uint32_t> g_triCache;
		std::mutex                                                   g_countMutex;
		std::vector<std::string>                                     g_countLines;  // last result, for the menu

		std::string DescribePass(int a_shader, ID3D11DepthStencilView* a_dsv, bool a_rtv)
		{
			std::string s = a_shader == 0 ? "lighting" : "utility";
			if (!a_dsv) {
				return s + (a_rtv ? ", colour, no depth" : ", no target");
			}
			auto t = std::ranges::find(g_targets, a_dsv);
			if (t == g_targets.end()) {
				g_targets.push_back(a_dsv);
				t = g_targets.end() - 1;
			}
			D3D11_DEPTH_STENCIL_VIEW_DESC d{};
			a_dsv->GetDesc(&d);
			UINT                                   w = 0, h = 0;
			Microsoft::WRL::ComPtr<ID3D11Resource> res;
			a_dsv->GetResource(res.GetAddressOf());
			Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
			if (res && SUCCEEDED(res.As(&tex))) {
				D3D11_TEXTURE2D_DESC td{};
				tex->GetDesc(&td);
				w = td.Width;
				h = td.Height;
			}
			s += a_rtv ? ", colour" : ", depth only";
			s += std::format(", depth target {} ({}x{}", t - g_targets.begin(), w, h);
			if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
				s += std::format(", slice {}", d.Texture2DArray.FirstArraySlice);
			}
			return s + ")";
		}

		DrawCat Classify(RE::BSRenderPass* a_pass, RE::BSGraphics::TriShape*& a_rd)
		{
			auto* geom = a_pass ? a_pass->geometry : nullptr;
			auto* rd = geom ? geom->GetGeometryRuntimeData().rendererData : nullptr;
			a_rd = rd;
			if (!rd) {
				return kCatOther;
			}
			const auto it = g_meshes.find(rd);
			if (it == g_meshes.end()) {
				return kCatOther;
			}
			const auto& m = it->second;
			if (m.kind == Kind::kLod) {
				return m.lod == LodState::kReady ? kCatLod : kCatOther;
			}
			if (m.kind != Kind::kTree) {
				return kCatOther;
			}
			auto* owner = FindOwner(geom);
			auto* ref = owner ? owner->GetUserData() : nullptr;
			if (ref) {
				const auto t = g_trees.find(ref->GetFormID());
				if (t != g_trees.end() && t->second.any && (t->second.zmax - t->second.zmin) * owner->world.scale < kMinBendHeight) {
					return kCatPlant;
				}
			}
			return kCatTree;
		}

		// Triangles in the shape's index buffer (16-bit indices). For LOD shapes that hold several
		// detail levels this is an upper bound.
		std::uint32_t Triangles(RE::BSGraphics::TriShape* a_rd)
		{
			if (!a_rd || !a_rd->indexBuffer || !LooksAlive(Native(a_rd->indexBuffer))) {
				return 0;
			}
			auto [it, fresh] = g_triCache.try_emplace(a_rd, 0u);
			if (fresh) {
				D3D11_BUFFER_DESC d{};
				Native(a_rd->indexBuffer)->GetDesc(&d);
				it->second = d.ByteWidth / 6;
			}
			return it->second;
		}

		void CountDraw(int a_shader, RE::BSRenderPass* a_pass)
		{
			if (GetCurrentThreadId() != g_mainThread || !g_ctx) {
				++g_offThread;
				return;
			}
			ID3D11RenderTargetView* rtv = nullptr;
			ID3D11DepthStencilView* dsv = nullptr;
			g_ctx->OMGetRenderTargets(1, &rtv, &dsv);
			const bool hasRtv = rtv != nullptr;
			auto       p = std::ranges::find_if(g_passes, [&](const PassCount& c) { return c.shader == a_shader && c.dsv == dsv && c.rtv == hasRtv; });
			if (p == g_passes.end()) {
				PassCount c;
				c.shader = a_shader;
				c.dsv = dsv;
				c.rtv = hasRtv;
				c.label = DescribePass(a_shader, dsv, hasRtv);
				g_passes.push_back(std::move(c));
				p = g_passes.end() - 1;
			}
			// the context keeps both bound; the pointers are only keys
			if (rtv) {
				rtv->Release();
			}
			if (dsv) {
				dsv->Release();
			}
			RE::BSGraphics::TriShape* rd = nullptr;
			const auto                cat = Classify(a_pass, rd);
			p->draws[cat]++;
			p->tris[cat] += Triangles(rd);
		}

		void ReportDrawCount()
		{
			constexpr const char* kNames[kCatCount] = { "trees", "plants <400", "tree LOD", "other" };
			const double          n = std::max(g_countTotal, 1);
			std::vector<std::string> lines;
			lines.push_back(std::format("Draws per frame, averaged over {} frames (k = thousand triangles):", g_countTotal));
			std::array<std::uint64_t, kCatCount> td{}, tt{};
			for (const auto& p : g_passes) {
				std::uint64_t all = 0, allTris = 0;
				for (int c = 0; c < kCatCount; ++c) {
					all += p.draws[c];
					allTris += p.tris[c];
					td[c] += p.draws[c];
					tt[c] += p.tris[c];
				}
				if (all / n < 0.5) {
					continue;
				}
				std::string s = std::format("  {}: {:.0f} ({:.0f}k)", p.label, all / n, allTris / n / 1000.0);
				for (int c = 0; c < kCatCount; ++c) {
					s += std::format(" | {} {:.0f} ({:.0f}k)", kNames[c], p.draws[c] / n, p.tris[c] / n / 1000.0);
				}
				lines.push_back(std::move(s));
			}
			std::string s = "  all passes:";
			for (int c = 0; c < kCatCount; ++c) {
				s += std::format(" {} {:.0f} ({:.0f}k){}", kNames[c], td[c] / n, tt[c] / n / 1000.0, c + 1 < kCatCount ? " |" : "");
			}
			lines.push_back(std::move(s));
			if (g_offThread) {
				lines.push_back(std::format("  {:.0f} draws per frame came from other threads and aren't sorted", g_offThread / n));
			}
			for (const auto& l : lines) {
				spdlog::info("{}", l);
			}
			{
				std::scoped_lock lock(g_countMutex);
				g_countLines = std::move(lines);
			}
			g_passes.clear();
			g_targets.clear();
			g_triCache.clear();
			g_countBusy.store(false);
		}

		// once per frame: start a count the menu asked for once the game runs, finish it when done
		void TickDrawCount(bool a_paused)
		{
			if (g_countFrames.load(std::memory_order_relaxed) > 0) {
				if (g_countFrames.fetch_sub(1) == 1) {
					ReportDrawCount();
				}
				return;
			}
			if (!a_paused && g_countRequest.load() > 0) {
				g_countTotal = g_countRequest.exchange(0);
				g_passes.clear();
				g_targets.clear();
				g_triCache.clear();
				g_offThread = 0;
				g_countFrames.store(g_countTotal);
			}
		}

		// ---- vtable hooks -----------------------------------------------------------------------
		// An exception (out of memory, mostly) must never unwind into the game: that ends it.
		void Contained(const char* a_where) noexcept
		{
			static int logged = 0;
			if (logged++ < 8) {
				spdlog::error("an error in {} was caught; that draw or frame is left as the game made it", a_where);
			}
		}

		template <int N>
		struct SetupGeometry
		{
			static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				Lean lean;
				try {
					if (g_timing) {
						const auto t0 = __rdtsc();
						BeforeDraw(a_pass, lean);
						g_hookTsc += __rdtsc() - t0;
					} else {
						BeforeDraw(a_pass, lean);
					}
					if (g_countFrames.load(std::memory_order_relaxed) > 0) {
						CountDraw(N, a_pass);
					}
				} catch (...) {
					Contained("a draw");
				}
				func(a_this, a_pass, a_flags);
				if (lean.geom) {  // the shader has read the transforms; put them back
					lean.geom->world = lean.world;
					lean.geom->previousWorld = lean.prev;
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		struct RestoreGeometry
		{
			static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
			{
				func(a_this, a_pass, a_flags);
				try {
					AfterDraw(a_pass);
				} catch (...) {
					Contained("a draw");
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		void HookShader(REL::VariantID a_vtbl, const char* a_name)
		{
			REL::Relocation<std::uintptr_t> vtbl{ a_vtbl };
			SetupGeometry<N>::func = vtbl.write_vfunc(0x6, SetupGeometry<N>::thunk);
			RestoreGeometry<N>::func = vtbl.write_vfunc(0x7, RestoreGeometry<N>::thunk);
			spdlog::info("hooked {} Setup/RestoreGeometry", a_name);
		}

		// A slice of the mesh cache per frame (all of it every ~2 s): let go of what the engine has
		// unloaded (we'd otherwise keep its vertex buffer and our copies alive), of what hasn't been
		// drawn for a long while, and of rest copies no bent tree uses any more.
		void SweepSlice()
		{
			static std::vector<RE::BSGraphics::TriShape*> dead;
			const auto                                    buckets = g_meshes.bucket_count();
			if (buckets == 0) {
				return;
			}
			const std::size_t per = std::max<std::size_t>(buckets / 120, 8);
			for (std::size_t k = 0; k < per; ++k) {
				if (++g_sweepBucket >= buckets) {
					g_sweepBucket = 0;
				}
				for (auto it = g_meshes.begin(g_sweepBucket); it != g_meshes.end(g_sweepBucket); ++it) {
					auto& m = it->second;
					// Only swaying LOD copies (GPU memory) expire when unseen for a minute. Everything else
					// stays until the engine unloads the mesh: a draw answered from the skip table doesn't
					// refresh lastSeen, and dropping a verdict meant reading back and analysing the same
					// mesh again (megabytes for a LOD block) every ~15 s.
					const bool expired = m.kind == Kind::kLod && m.lod == LodState::kReady && g_frame - m.lastSeen > 3600;
					if (expired || OnlyOurs(m.origVB.Get(), 1)) {
						dead.push_back(it->first);
					} else if (m.restSRV && OnlyOurs(m.restSRV.Get(), 1)) {
						m.restSRV.Reset();
						m.rest.Reset();
					}
				}
			}
			for (auto* rd : dead) {
				g_meshes.erase(rd);
				ForgetSkip(rd);  // its addresses may come back as another mesh
			}
			dead.clear();
		}

		void ClearCache()
		{
			UndoSwap();
			g_instances.clear();
			g_slots.clear();
			g_wanted.clear();
			g_trees.clear();
			g_groups.clear();  // their jobs are dropped by the worker once nobody holds them
			g_lodDrawn.clear();
			g_meshes.clear();
			g_skip.fill(0);  // verdicts depend on settings (exclude words, statics, skinned trees)
			g_loggedLod = 0;
			g_loggedTree = 0;
		}

		void RefreshStats()
		{
			Stats st;
			st.tracked = static_cast<std::uint32_t>(g_meshes.size());
			for (const auto& [rd, m] : g_meshes) {
				if (m.kind == Kind::kLod) {
					if (m.lod == LodState::kReady) {
						st.lodShapes++;
						st.lodTrees += m.trees;
						st.lodTrunks += m.trunks;
						st.gpuBytes += m.vbBytes + static_cast<std::uint64_t>(m.moverCount) * sizeof(Analyze::Mover);
					} else if (m.lod != LodState::kRejected) {
						st.lodPending++;
					}
				} else if (m.kind == Kind::kTree) {
					st.treeMeshes++;
					if (m.rest) {
						st.gpuBytes += m.vbBytes;
					}
				}
			}
			for (const auto& [g, inst] : g_instances) {
				st.gpuBytes += inst.vbBytes;
			}
			st.bentTrees = static_cast<std::uint32_t>(std::ranges::count_if(g_slots, [](const auto& kv) { return !kv.second.leaving; }));
			st.leanedShapes = g_lastLeaned;
			st.dispatches = g_lastDispatchCount;
			st.cpuAvgMs = g_costAvgMs;
			st.cpuMaxMs = g_costMaxMs;
			st.catchUps = static_cast<std::uint32_t>(g_lastCatchUps);
			st.skipped = g_lastSkipped;
			g_stats = st;
		}
	}

	void Install()
	{
		g_mainThread = GetCurrentThreadId();  // SKSE loads plugins on the game's main thread
		HookShader<0>(RE::VTABLE_BSLightingShader[0], "BSLightingShader");
		HookShader<1>(RE::VTABLE_BSUtilityShader[0], "BSUtilityShader");
	}

	void OnPostLoad()
	{
		g_windswept = GetModuleHandleW(L"K747_LodWind.dll") != nullptr;
		if (g_windswept) {
			spdlog::warn("Windswept (K747_LodWind.dll, needs Community Shaders) is loaded too.{}",
				Settings::Get().yieldToWindswept ? " Sway stays off so trees don't sway twice (bYieldToWindswept)." : "");
		}
	}

	void RequestRebuild() { g_rebuild = true; }

	void OnFrame(float a_dt)
	{
		const auto start = Ticks();
		g_mainThread = GetCurrentThreadId();
		// the menu is open, or the numbers go to the log (VR has no SKSE Menu Framework)
		g_timing = g_frame - g_statsAsked.load(std::memory_order_relaxed) < 120 || Settings::Get().logPerformance;
		UndoSwap();
		++g_frame;
		g_newThisFrame = 0;
		g_lastLeaned = g_leaned;
		g_leaned = 0;
		g_lastCatchUps = g_catchUps + g_lodCatchUps;
		g_catchUps = 0;
		g_lodCatchUps = 0;
		g_dt = std::clamp(a_dt, 0.0f, 0.1f);

		const auto& cfg = Settings::Get();
		Analyze::BendLine(cfg.trunkStiffness, cfg.nearBendExponent, g_bendA, g_bendB);
		auto*       ui = RE::UI::GetSingleton();
		const bool  paused = ui && ui->GameIsPaused();
		Wind::Update(a_dt, paused);
		TickDrawCount(paused);

		if (auto* pcam = RE::PlayerCamera::GetSingleton(); pcam && pcam->cameraRoot) {
			g_cam = pcam->cameraRoot->world.translate;
		}

		const char* idle = nullptr;
		if (!cfg.enabled) {
			idle = "disabled";
		} else if (g_windswept && cfg.yieldToWindswept) {
			idle = "Windswept (CS) is loaded";
		} else if (g_gpuFailed) {
			idle = "GPU setup failed, see log";
		} else if (ui && ui->IsMenuOpen(RE::MapMenu::MENU_NAME)) {
			idle = "map open";
		} else if (auto* pc = RE::PlayerCharacter::GetSingleton()) {
			if (auto* cell = pc->GetParentCell(); !cell || cell->IsInteriorCell()) {
				idle = cell ? "interior" : "no cell";
			}
		} else {
			idle = "no player";
		}
		g_idleReason = idle ? idle : "";
		g_active.store(idle == nullptr, std::memory_order_relaxed);

		if (g_rebuild) {
			g_rebuild = false;
			ClearCache();
			spdlog::info("rebuild requested: everything will be looked at again");
		}

		if (g_ctx && !g_gpuFailed) {
			PollGroups();  // read-backs and finished analyses, even while idle
		}
		if (g_active.load(std::memory_order_relaxed)) {
			UpdateSlots();
			RunDispatches();
		} else {
			g_wanted.clear();
			g_lodDrawn.clear();
			g_lastDispatchCount = 0;
			g_lastSkipped = 0;
		}

		// Statistics walk every cached mesh: only while the menu shows them.
		if (g_timing && g_frame % 30 == 0) {
			RefreshStats();
		}
		if (cfg.logPerformance) {
			// every 600 frames: the menu's cost numbers plus the real frame rate (from the clock, not the game's dt)
			static std::int64_t logStart = 0;
			if (g_frame % 600 == 0) {
				const auto  now = Ticks();
				const auto& st = g_stats;
				if (logStart) {
					spdlog::info("performance: plugin {:.3f} ms per frame (worst {:.3f}), {:.1f} fps; {} trees bent, {} dispatches ({} skipped), "
								 "{} shapes leaned, {} catch-ups{}",
						st.cpuAvgMs, st.cpuMaxMs, 600.0 * 1000.0 / std::max(TicksToMs(now - logStart), 1.0), st.bentTrees, st.dispatches, st.skipped,
						st.leanedShapes, st.catchUps, idle ? std::format(", idle: {}", idle) : "");
				}
				logStart = now;
			}
			if (g_frame % 3600 == 1800 && !paused) {
				RequestDrawCount(300);  // its report goes to the log too
			}
		}

		// Small, bounded cleanups every frame instead of one big sweep every second (that was a
		// regular hitch with tens of thousands of cached meshes).
		SweepSlice();
		AgeSkip();
		if (g_frame % 60 == 0) {
			std::erase_if(g_trees, [](const auto& kv) { return g_frame - kv.second.seen > 600; });
			std::erase_if(g_instances, [](const auto& kv) {
				const auto& inst = kv.second;
				// held by this instance and its mesh only: the tree unloaded
				return g_frame - inst.lastSeen > 300 || !g_slots.contains(inst.ref) || OnlyOurs(inst.origVB.Get(), 2);
			});
		}
		EndFrameTiming(start);
	}

	void RequestDrawCount(int a_frames)
	{
		g_countBusy.store(true);
		g_countRequest.store(std::max(a_frames, 1));
	}

	bool DrawCountRunning() { return g_countBusy.load(); }

	std::vector<std::string> GetDrawCount()
	{
		std::scoped_lock lock(g_countMutex);
		return g_countLines;
	}

	Stats GetStats()
	{
		g_statsAsked.store(g_frame, std::memory_order_relaxed);  // the menu is looking: keep them fresh
		Stats s = g_stats;  // plain copy; the menu only displays it
		s.active = g_active.load(std::memory_order_relaxed);
		s.gpuFailed = g_gpuFailed;
		s.windsweptLoaded = g_windswept;
		s.idleReason = g_idleReason;
		return s;
	}
}
