#include "Analyze.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numeric>
#include <span>
#include <unordered_map>
#ifdef ANALYZE_DEBUG
#	include <cstdio>
#endif

namespace Analyze
{
	namespace
	{
		struct V3
		{
			float x, y, z;
		};
		V3    operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
		V3    operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		V3    operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
		float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
		V3    Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
		float Len(V3 a) { return std::sqrt(Dot(a, a)); }
		V3    Norm(V3 a)
		{
			const float l = Len(a);
			return l > 1e-12f ? a * (1.0f / l) : V3{ 0, 0, 0 };
		}
		float Sat(float v) { return std::clamp(v, 0.0f, 1.0f); }

		struct DSU
		{
			std::vector<std::uint32_t> p;
			explicit DSU(std::size_t n) : p(n) { std::iota(p.begin(), p.end(), 0u); }
			std::uint32_t Find(std::uint32_t x)
			{
				while (p[x] != x) {
					p[x] = p[p[x]];
					x = p[x];
				}
				return x;
			}
			void Unite(std::uint32_t a, std::uint32_t b)
			{
				a = Find(a);
				b = Find(b);
				if (a != b) {
					p[b] = a;
				}
			}
		};

		std::uint32_t Hash(std::int64_t a, std::int64_t b)
		{
			std::uint64_t h = static_cast<std::uint64_t>(a) * 0x9E3779B97F4A7C15ull ^ (static_cast<std::uint64_t>(b) + 0x632BE59BD9B4E019ull);
			h ^= h >> 31;
			h *= 0xBF58476D1CE4E5B9ull;
			h ^= h >> 29;
			return static_cast<std::uint32_t>(h);
		}

		std::uint64_t CellKey(int a, int b)
		{
			return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a)) << 32) | static_cast<std::uint32_t>(b);
		}

		// Plan-view box that grows as pieces join it; used to keep groups no wider than one tree.
		struct Box
		{
			float a0, a1, b0, b1, cardW;
		};
	}

	float HalfToFloat(std::uint16_t a_h)
	{
		const std::uint32_t s = (a_h & 0x8000u) << 16;
		std::uint32_t       e = (a_h >> 10) & 0x1Fu;
		std::uint32_t       m = a_h & 0x3FFu;
		std::uint32_t       bits;
		if (e == 0) {
			if (m == 0) {
				bits = s;
			} else {  // subnormal
				e = 127 - 15 + 1;
				while ((m & 0x400u) == 0) {
					m <<= 1;
					--e;
				}
				m &= 0x3FFu;
				bits = s | (e << 23) | (m << 13);
			}
		} else if (e == 31) {
			bits = s | 0x7F800000u | (m << 13);
		} else {
			bits = s | ((e + 127 - 15) << 23) | (m << 13);
		}
		float f;
		std::memcpy(&f, &bits, 4);
		return f;
	}

	Result Run(const Input& a_in)
	{
		Result      out;
		const auto& P = a_in.params;
		const auto  shapeCount = a_in.shapes.size();
		out.movers.resize(shapeCount);

		// ---- positions of every shape in one list ----------------------------------------------
		std::vector<V3>            pos;
		std::vector<std::uint32_t> base(shapeCount + 1, 0);
		std::vector<std::uint16_t> vertShape;
		{
			std::size_t verts = 0;
			for (const auto& sh : a_in.shapes) {
				verts += sh.vertexCount;
			}
			pos.reserve(verts);
			vertShape.reserve(verts);
		}
		for (std::size_t s = 0; s < shapeCount; ++s) {
			base[s] = static_cast<std::uint32_t>(pos.size());
			const auto& sh = a_in.shapes[s];
			const auto  vc = sh.vertexCount;
			if (vc < 3 || sh.stride < 8 || sh.vertices.size() < static_cast<std::size_t>(vc) * sh.stride || sh.indices.size() < 3) {
				continue;
			}
			for (std::uint32_t i = 0; i < vc; ++i) {
				const std::uint8_t* v = sh.vertices.data() + static_cast<std::size_t>(i) * sh.stride;
				V3                  p;
				if (sh.fullPrecision) {
					std::memcpy(&p, v, 12);
				} else {
					std::uint16_t h[3];
					std::memcpy(h, v, 6);
					p = { HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]) };
				}
				if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
					p = { 0, 0, 0 };
				}
				pos.push_back(p);
				vertShape.push_back(static_cast<std::uint16_t>(s));
			}
		}
		base[shapeCount] = static_cast<std::uint32_t>(pos.size());
		const auto n = static_cast<std::uint32_t>(pos.size());
		auto       trustedVertex = [&](std::uint32_t v) { return P.trustCards || a_in.shapes[vertShape[v]].trusted; };
		const bool anyTrusted = P.trustCards || std::ranges::any_of(a_in.shapes, [](const Shape& sh) { return sh.trusted; });

		std::vector<std::array<std::uint32_t, 3>> tris;
		{
			std::size_t count = 0;
			for (const auto& sh : a_in.shapes) {
				count += sh.indices.size() / 3;
			}
			tris.reserve(count);
		}
		for (std::size_t s = 0; s < shapeCount; ++s) {
			const auto count = base[s + 1] - base[s];
			if (count == 0) {
				continue;
			}
			const auto& idx = a_in.shapes[s].indices;
			for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
				const std::uint32_t a = idx[t], b = idx[t + 1], c = idx[t + 2];
				if (a >= count || b >= count || c >= count || a == b || b == c || a == c) {
					continue;
				}
				tris.push_back({ a + base[s], b + base[s], c + base[s] });
			}
		}
		if (n < 3 || tris.empty()) {
			return out;
		}

		// ---- basis: up and two horizontals ---------------------------------------------------
		V3 up = Norm({ a_in.up[0], a_in.up[1], a_in.up[2] });
		if (Len(up) < 0.5f) {
			up = { 0, 0, 1 };
		}
		V3       e1 = std::fabs(up.x) < 0.9f ? Norm(Cross(up, { 1, 0, 0 })) : Norm(Cross(up, { 0, 1, 0 }));
		const V3 e2 = Norm(Cross(up, e1));
		e1 = Norm(Cross(e2, up));

		const float ws = a_in.worldScale > 1e-6f ? a_in.worldScale : 1.0f;
		const float toLocal = 1.0f / ws;
		const float minH = P.minTreeHeight * toLocal;
		const float maxH = P.maxTreeHeight * toLocal;

		// ---- connected components (by shared indices; never across shapes) -------------------
		DSU               dsu(n);
		std::vector<bool> used(n, false);
		for (const auto& t : tris) {
			dsu.Unite(t[0], t[1]);
			dsu.Unite(t[0], t[2]);
			used[t[0]] = used[t[1]] = used[t[2]] = true;
		}

		// Flat lists, not one vector per piece (a forest block has ~300k pieces): a component id per
		// vertex, then every component's vertices in one array, in vertex order.
		std::vector<std::uint32_t> vertComp(n, UINT32_MAX);
		std::uint32_t              compCount = 0;
		{
			std::vector<std::uint32_t> rootId(n, UINT32_MAX);
			for (std::uint32_t i = 0; i < n; ++i) {
				if (!used[i]) {
					continue;
				}
				auto& id = rootId[dsu.Find(i)];
				if (id == UINT32_MAX) {
					id = compCount++;
				}
				vertComp[i] = id;
			}
		}
		std::vector<std::uint32_t> compStart(compCount + 1, 0), compList;
		for (std::uint32_t i = 0; i < n; ++i) {
			if (vertComp[i] != UINT32_MAX) {
				compStart[vertComp[i] + 1]++;
			}
		}
		for (std::uint32_t c = 0; c < compCount; ++c) {
			compStart[c + 1] += compStart[c];
		}
		compList.resize(compStart[compCount]);
		{
			std::vector<std::uint32_t> cursor(compStart.begin(), compStart.end() - 1);
			for (std::uint32_t i = 0; i < n; ++i) {
				if (vertComp[i] != UINT32_MAX) {
					compList[cursor[vertComp[i]]++] = i;
				}
			}
		}
		auto compVerts = [&](std::uint32_t c) { return std::span<const std::uint32_t>(compList.data() + compStart[c], compStart[c + 1] - compStart[c]); };
		out.components = compCount;

		// area-weighted normal per component (only for small ones)
		std::vector<V3> compNormal(compCount, V3{ 0, 0, 0 });
		for (const auto& t : tris) {
			const auto ci = vertComp[t[0]];
			if (compVerts(ci).size() > static_cast<std::size_t>(P.maxCardVertices)) {
				continue;
			}
			// Both faces of a two-sided card would cancel out; orient each triangle to agree with the first.
			V3 tn = Cross(pos[t[1]] - pos[t[0]], pos[t[2]] - pos[t[0]]);
			if (Dot(tn, compNormal[ci]) < 0.0f) {
				tn = tn * -1.0f;
			}
			compNormal[ci] = compNormal[ci] + tn;
		}

		// ---- parts: every component, measured in the up/e1/e2 basis -----------------------------
		// A part is a flat card (upright or lying flat) or, in tree-only shapes, any small piece of
		// geometry: 3D tree LOD builds trees out of a trunk and many small tilted, folded and welded
		// planes, and none of those is a clean upright card.
		struct Part
		{
			std::uint32_t comp = 0;
			bool          card = false, upright = false, flat = false;
			bool          trusted = false;  // from a tree-only shape
			float         a0 = 0, a1 = 0, b0 = 0, b1 = 0, z0 = 0, z1 = 0;  // box along e1, e2, up
			float         Width() const { return std::max(a1 - a0, b1 - b0); }
			float         Height() const { return z1 - z0; }
			float         Ca() const { return 0.5f * (a0 + a1); }
			float         Cb() const { return 0.5f * (b0 + b1); }
		};
		std::vector<Part> parts;
		const float       maxW = std::max(P.maxTreeWidth, 1.0f) * toLocal;
		for (std::uint32_t ci = 0; ci < compCount; ++ci) {
			const auto vs = compVerts(ci);
			if (vs.size() < 3) {
				continue;
			}
			Part pt{};
			pt.comp = ci;
			pt.a0 = pt.b0 = pt.z0 = 1e30f;
			pt.a1 = pt.b1 = pt.z1 = -1e30f;
			V3 c{ 0, 0, 0 };
			for (auto v : vs) {
				const float a = Dot(pos[v], e1), b = Dot(pos[v], e2), z = Dot(pos[v], up);
				pt.a0 = std::min(pt.a0, a);
				pt.a1 = std::max(pt.a1, a);
				pt.b0 = std::min(pt.b0, b);
				pt.b1 = std::max(pt.b1, b);
				pt.z0 = std::min(pt.z0, z);
				pt.z1 = std::max(pt.z1, z);
				c = c + pos[v];
			}
			c = c * (1.0f / static_cast<float>(vs.size()));
			if (pt.Width() > maxW || pt.Height() > maxH) {
				continue;  // wider or taller than any tree: terrain, buildings, mountains
			}
			if (vs.size() <= static_cast<std::size_t>(P.maxCardVertices)) {
				const V3 nrm = Norm(compNormal[ci]);
				if (Len(nrm) > 0.5f) {
					const float extent = Len(V3{ pt.a1 - pt.a0, pt.b1 - pt.b0, pt.Height() });
					float       dev = 0.0f;
					for (auto v : vs) {
						dev = std::max(dev, std::fabs(Dot(pos[v] - c, nrm)));
					}
					if (dev <= std::max(1.0f, 0.03f * extent)) {
						const float nz = std::fabs(Dot(nrm, up));
						pt.upright = nz < 0.3f;
						pt.flat = nz > 0.85f;
						pt.card = pt.upright || pt.flat;
					}
				}
			}
			if (pt.card) {
				out.cards++;
			}
			pt.trusted = trustedVertex(vs[0]);
			if (pt.trusted) {
				if (vs.size() > static_cast<std::size_t>(P.maxPartVertices)) {
					continue;
				}
			} else if (!pt.card && !(anyTrusted && vs.size() <= static_cast<std::size_t>(P.maxCardVertices))) {
				// mixed shapes (rocks, buildings): only clean cards can be trees, and next to a tree-only
				// shape also small pieces, which may be leaves of its trunks' crowns
				continue;
			}
			parts.push_back(pt);
		}
		if (parts.empty()) {
			return out;
		}

		// ---- billboard trees: upright cards of one billboard -----------------------------------
		// Cards of one billboard stand on the same foot, are about as tall as each other, overlap or
		// touch in plan view, and together are hardly wider than one card: crossed on one axis,
		// crossed but shifted off-centre (DynDOLOD "Adjust"), or four standing in a square. Two
		// neighbouring trees fail the width test, so a forest never chains into one tree.
		std::vector<std::uint32_t> billboard;  // part indices that may be billboard cards
		float                      maxCardW = 0.0f;
		for (std::uint32_t i = 0; i < parts.size(); ++i) {
			if (parts[i].upright && parts[i].Height() >= minH * 0.5f) {
				billboard.push_back(i);
				maxCardW = std::max(maxCardW, parts[i].Width());
			}
		}
		const float cell = std::clamp(maxCardW, 16.0f * toLocal, maxW);
		auto        cellOf = [&](float v) { return static_cast<int>(std::floor(v / cell)); };

		DSU              set(parts.size());
		std::vector<Box> box(parts.size());
		for (std::uint32_t i = 0; i < parts.size(); ++i) {
			box[i] = { parts[i].a0, parts[i].a1, parts[i].b0, parts[i].b1, parts[i].Width() };
		}
		{
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
			for (auto i : billboard) {
				grid[CellKey(cellOf(parts[i].Ca()), cellOf(parts[i].Cb()))].push_back(i);
			}
			for (auto i : billboard) {
				const auto& A = parts[i];
				const int   gx = cellOf(A.Ca()), gy = cellOf(A.Cb());
				for (int dx = -1; dx <= 1; ++dx) {
					for (int dy = -1; dy <= 1; ++dy) {
						auto it = grid.find(CellKey(gx + dx, gy + dy));
						if (it == grid.end()) {
							continue;
						}
						for (auto j : it->second) {
							if (j <= i) {
								continue;
							}
							const auto& B = parts[j];
							const float tol = 0.04f * std::max(A.Width(), B.Width()) + 4.0f * toLocal;
							const float hA = A.Height(), hB = B.Height();
							if (A.a0 - tol > B.a1 || B.a0 - tol > A.a1 || A.b0 - tol > B.b1 || B.b0 - tol > A.b1) {
								continue;  // apart in plan view
							}
							if (std::fabs(A.z0 - B.z0) > 0.1f * std::max(hA, hB) + 8.0f * toLocal || std::min(hA, hB) < 0.6f * std::max(hA, hB)) {
								continue;  // different foot or very different height: not one billboard
							}
							const auto ra = set.Find(i), rb = set.Find(j);
							if (ra == rb) {
								continue;
							}
							const Box m{ std::min(box[ra].a0, box[rb].a0), std::max(box[ra].a1, box[rb].a1), std::min(box[ra].b0, box[rb].b0),
								std::max(box[ra].b1, box[rb].b1), std::max(box[ra].cardW, box[rb].cardW) };
							if (std::max(m.a1 - m.a0, m.b1 - m.b0) > 1.3f * m.cardW + tol) {
								continue;  // wider than one billboard: two trees side by side
							}
							set.Unite(ra, rb);
							box[set.Find(ra)] = m;
						}
					}
				}
			}
		}

		struct Tree
		{
			std::vector<std::uint32_t> parts;
			int                        upright = 0, flat = 0;
			bool                       trusted = true;  // every card from a tree-only shape
			float                      a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
			void                       Add(const Part& a_p, std::uint32_t a_idx)
			{
				parts.push_back(a_idx);
				trusted = trusted && a_p.trusted;
				(a_p.upright ? upright : flat)++;
				a0 = std::min(a0, a_p.a0);
				a1 = std::max(a1, a_p.a1);
				b0 = std::min(b0, a_p.b0);
				b1 = std::max(b1, a_p.b1);
				z0 = std::min(z0, a_p.z0);
				z1 = std::max(z1, a_p.z1);
			}
		};
		std::unordered_map<std::uint32_t, std::uint32_t> rootToTree;
		std::vector<Tree>                                trees;
		for (auto i : billboard) {
			auto [it, inserted] = rootToTree.try_emplace(set.Find(i), static_cast<std::uint32_t>(trees.size()));
			if (inserted) {
				trees.emplace_back();
			}
			trees[it->second].Add(parts[i], i);
		}

		// A flat card joins the billboard it sits on (centre inside, within the crown's height).
		{
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> treeGrid;
			for (std::uint32_t ti = 0; ti < trees.size(); ++ti) {
				const auto& t = trees[ti];
				treeGrid[CellKey(cellOf(0.5f * (t.a0 + t.a1)), cellOf(0.5f * (t.b0 + t.b1)))].push_back(ti);
			}
			for (std::uint32_t i = 0; i < parts.size(); ++i) {
				const auto& c = parts[i];
				if (!c.flat) {
					continue;
				}
				const float ca = c.Ca(), cb = c.Cb(), cz = 0.5f * (c.z0 + c.z1);
				const int   gx = cellOf(ca), gy = cellOf(cb);
				int         best = -1;
				for (int dx = -1; dx <= 1 && best < 0; ++dx) {
					for (int dy = -1; dy <= 1 && best < 0; ++dy) {
						auto it = treeGrid.find(CellKey(gx + dx, gy + dy));
						if (it == treeGrid.end()) {
							continue;
						}
						for (auto ti : it->second) {
							const auto& t = trees[ti];
							const float h = t.z1 - t.z0;
							if (ca >= t.a0 && ca <= t.a1 && cb >= t.b0 && cb <= t.b1 && cz > t.z0 + 0.1f * h && cz < t.z1 + 0.05f * h) {
								best = static_cast<int>(ti);
								break;
							}
						}
					}
				}
				if (best >= 0) {
					trees[best].Add(c, i);
				}
			}
		}

		// ---- accepted billboard trees ------------------------------------------------------------
		struct BB
		{
			std::uint32_t tree;
			float         ca, cb, halfW;
		};
		std::vector<BB>   accepted;
		std::vector<bool> taken(parts.size(), false);
		for (std::uint32_t ti = 0; ti < trees.size(); ++ti) {
			const auto& t = trees[ti];
			const float h = t.z1 - t.z0;
			const float width = std::max(t.a1 - t.a0, t.b1 - t.b0);
			if (h < minH || h > maxH || width <= 0.0f) {
				continue;
			}
			const bool single = t.upright == 1 && t.flat == 0;
			if (!t.trusted) {
				if (single && (!P.acceptSingleCards || h < P.singleCardMinAspect * width)) {
					continue;
				}
				if (!single && h < 0.5f * width) {
					continue;  // far wider than tall: a fence or a wall corner, not a tree
				}
			}
			if (single) {
				out.singleCardTrees++;
			}
			out.trees++;
			out.parts += static_cast<std::uint32_t>(t.parts.size());
			for (auto pi : t.parts) {
				taken[pi] = true;
			}
			accepted.push_back({ ti, 0.5f * (t.a0 + t.a1), 0.5f * (t.b0 + t.b1), std::max(0.5f * width, 1e-3f) });
		}

		// ---- emitting movers ------------------------------------------------------------------------
		// A tree entry for every foot; dropped again if none of its vertices move.
		auto addTree = [&](V3 a_anchor, float a_rnd, float a_scale) {
			TreeInfo t{};
			t.anchor[0] = a_anchor.x;
			t.anchor[1] = a_anchor.y;
			t.anchor[2] = a_anchor.z;
			t.rnd = a_rnd;
			t.scale = a_scale;
			out.treeInfo.push_back(t);
			return static_cast<std::uint32_t>(out.treeInfo.size() - 1);
		};
		std::size_t movedSinceTree = 0;
		auto        endTree = [&] {
            if (movedSinceTree == 0) {
                out.treeInfo.pop_back();
            }
            movedSinceTree = 0;
		};
		// Movers are collected in one list sized once (a vertex moves at most once), then handed to
		// their shapes with exact sizes: no vector grows while a block is analysed.
		std::vector<Mover> emitted;
		emitted.reserve(n);
		auto finish = [&] {
			std::vector<std::uint32_t> count(shapeCount, 0);
			for (const auto& m : emitted) {
				count[vertShape[m.vid]]++;
			}
			for (std::size_t s = 0; s < shapeCount; ++s) {
				out.movers[s].reserve(count[s]);
			}
			for (auto m : emitted) {
				const auto s = vertShape[m.vid];
				m.vid -= base[s];
				out.movers[s].push_back(m);
			}
		};
		auto unorm16 = [](float v) { return static_cast<std::uint32_t>(std::lround(Sat(v) * 65535.0f)); };
		// a_halfW > 0: a billboard (flutter by distance from its centre, flagged in the lowest radial bit); otherwise a 3D
		// piece, which flutters by its height when a_canopy (crown pieces) and not at all when not (trunks)
		auto emit = [&](std::uint32_t a_comp, float a_ground, float a_h, std::uint32_t a_tree, float a_ca, float a_cb, float a_halfW, bool a_canopy) {
			bool any = false;
			for (auto v : compVerts(a_comp)) {
				const V3    p = pos[v];
				const float bend = Sat((Dot(p, up) - a_ground) / a_h);
				if (bend <= 1e-3f) {
					continue;  // the foot never moves
				}
				Mover m{};
				m.vid = v;  // global for now; finish() makes it shape-local
				m.pos[0] = p.x;
				m.pos[1] = p.y;
				m.pos[2] = p.z;
				const float         radial = a_halfW > 0.0f ? Sat(std::hypot(Dot(p, e1) - a_ca, Dot(p, e2) - a_cb) / a_halfW) : a_canopy ? bend : 0.0f;
				const std::uint32_t r16 = a_halfW > 0.0f ? (unorm16(radial) | 1u) : (unorm16(radial) & ~1u);
				m.weights = std::max(unorm16(bend), 1u) | (r16 << 16);
				m.tree = a_tree;
				emitted.push_back(m);
				++movedSinceTree;
				any = true;
			}
			return any;
		};
		auto rndAt = [&](float a, float b) {
			const auto h = Hash(static_cast<std::int64_t>(std::floor(a * ws)), static_cast<std::int64_t>(std::floor(b * ws)));
			return static_cast<float>(h & 0xFFFFFF) / 16777216.0f;
		};
		auto scaleFor = [&](float h) { return std::clamp(std::sqrt(h * ws / std::max(P.referenceTreeHeight, 1.0f)), 0.5f, 1.6f); };
		auto at = [&](float a, float b, float z) { return e1 * a + e2 * b + up * z; };
		auto emitBillboard = [&](const BB& bb, float a_ground, float a_h, std::uint32_t a_tree) {
			for (auto pi : trees[bb.tree].parts) {
				emit(parts[pi].comp, a_ground, a_h, a_tree, bb.ca, bb.cb, bb.halfW, false);
			}
		};

		// Mixed shapes: only billboards, each standing on its own foot.
		if (!anyTrusted) {
			for (const auto& bb : accepted) {
				const auto& t = trees[bb.tree];
				emitBillboard(bb, t.z0, t.z1 - t.z0, addTree(at(bb.ca, bb.cb, t.z0), rndAt(bb.ca, bb.cb), scaleFor(t.z1 - t.z0)));
				endTree();
			}
			finish();
			return out;
		}

		// ---- tree-only shapes: every tree gets one foot ------------------------------------------
		// Units are accepted billboard trees and every other piece. The tall pieces standing on the
		// local ground are trunks. Each trunk or billboard is a foot, and every other piece (leaf
		// cards, branches, a billboard crown floating above a 3D trunk) joins the nearest foot it
		// can belong to. All of a tree's pieces then sway as one: same wind sample, same phase, same
		// ground, same height. Pieces with no foot in reach are crowns whose trunk lives in a shape
		// that doesn't sway; they bend from their own base so they stay attached to it.
		struct Unit
		{
			int           bb = -1;  // index into accepted, or -1 for a single part
			std::uint32_t part = 0;
			float         a0, a1, b0, b1, z0, z1;
			float         bx, by;          // plan position of its base
			float         G = 0, T = 0;    // local ground and top
			bool          trunk = false;
			bool          trusted = false;  // from a tree-only shape (a billboard: all its cards)
			int           foot = -1;
			float         Ca() const { return 0.5f * (a0 + a1); }
			float         Cb() const { return 0.5f * (b0 + b1); }
			float         Height() const { return z1 - z0; }
		};
		std::vector<Unit> units;
		units.reserve(parts.size());
		for (std::uint32_t k = 0; k < accepted.size(); ++k) {
			const auto& t = trees[accepted[k].tree];
			Unit        u{};
			u.bb = static_cast<int>(k);
			u.a0 = t.a0;
			u.a1 = t.a1;
			u.b0 = t.b0;
			u.b1 = t.b1;
			u.z0 = t.z0;
			u.z1 = t.z1;
			u.bx = accepted[k].ca;
			u.by = accepted[k].cb;
			u.trusted = t.trusted;
			units.push_back(u);
		}
		for (std::uint32_t i = 0; i < parts.size(); ++i) {
			if (taken[i]) {
				continue;
			}
			const auto& pt = parts[i];
			Unit        u{};
			u.part = i;
			u.a0 = pt.a0;
			u.a1 = pt.a1;
			u.b0 = pt.b0;
			u.b1 = pt.b1;
			u.z0 = pt.z0;
			u.z1 = pt.z1;
			// base position: the centre of its lowest tenth (a trunk's foot, not the middle of its branches)
			const float lim = pt.z0 + 0.1f * pt.Height() + 1e-3f;
			double      sa = 0, sb = 0;
			int         cnt = 0;
			for (auto v : compVerts(pt.comp)) {
				if (Dot(pos[v], up) <= lim) {
					sa += Dot(pos[v], e1);
					sb += Dot(pos[v], e2);
					++cnt;
				}
			}
			u.bx = cnt ? static_cast<float>(sa / cnt) : pt.Ca();
			u.by = cnt ? static_cast<float>(sb / cnt) : pt.Cb();
			u.trusted = pt.trusted;
			units.push_back(u);
		}

		// local ground and top: lowest base and highest point within ~500 units
		{
			const float g = 256.0f * toLocal;
			auto        gOf = [&](float v) { return static_cast<int>(std::floor(v / g)); };
			std::unordered_map<std::uint64_t, std::pair<float, float>> lowHigh;
			for (const auto& u : units) {
				auto [it, inserted] = lowHigh.try_emplace(CellKey(gOf(u.bx), gOf(u.by)), u.z0, u.z1);
				if (!inserted) {
					it->second.first = std::min(it->second.first, u.z0);
					it->second.second = std::max(it->second.second, u.z1);
				}
			}
			for (auto& u : units) {
				const int gx = gOf(u.bx), gy = gOf(u.by);
				u.G = u.z0;
				u.T = u.z1;
				for (int dx = -2; dx <= 2; ++dx) {
					for (int dy = -2; dy <= 2; ++dy) {
						if (auto it = lowHigh.find(CellKey(gx + dx, gy + dy)); it != lowHigh.end()) {
							u.G = std::min(u.G, it->second.first);
							u.T = std::max(u.T, it->second.second);
						}
					}
				}
			}
		}

		// ---- trunks: columns that rise unbroken from the ground ----------------------------------
		// DynDOLOD's 3D tree LOD has no tall trunk piece: a trunk is a stack of small segments (no
		// piece is more than a few hundred units tall, the trees are ~2000). On a fine plan grid, each
		// cell gets the height its pieces reach without a gap from the ground. Under a trunk that is
		// tall; under the rest of a crown there is open air between ground and leaves. The peaks of
		// this height map are the trunks: their ground-level pieces become the trees' feet.
		{
			const float cs = 48.0f * toLocal;
			auto        cOf = [&](float v) { return static_cast<int>(std::floor(v / cs)); };
			struct Entry
			{
				std::uint64_t key;
				float         z0, z1;
				std::uint32_t unit;
			};
			std::vector<Entry> entries;
			entries.reserve(units.size());
			for (std::uint32_t i = 0; i < units.size(); ++i) {
				if (units[i].bb < 0 && units[i].trusted) {  // walls and posts of mixed shapes are no trunks
					entries.push_back({ CellKey(cOf(units[i].bx), cOf(units[i].by)), units[i].z0, units[i].z1, i });
				}
			}
			std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.key != b.key ? a.key < b.key : a.z0 < b.z0; });

			struct Column
			{
				std::size_t first, last;  // its entries
				float       ground, height, bx, by;
			};
			std::vector<Column> columns;
			const float         gap = 48.0f * toLocal;
			for (std::size_t a = 0; a < entries.size();) {
				std::size_t b = a;
				while (b < entries.size() && entries[b].key == entries[a].key) {
					++b;
				}
				const auto& low = units[entries[a].unit];
				const float hl = low.T - low.G;
				if (hl >= minH && entries[a].z0 <= low.G + 0.15f * hl) {  // standing on the ground (the band forgives slopes)
					float top = entries[a].z1;
					for (std::size_t k = a + 1; k < b && entries[k].z0 <= top + gap; ++k) {
						top = std::max(top, entries[k].z1);
					}
					const float height = top - entries[a].z0;
					// A quarter of the tree's height at least: shrubs, ground cover and the leaf columns of a
					// crown are no trunks. Better to merge two trees than to split one.
					if (height >= std::max(0.5f * minH, 0.25f * hl)) {
						columns.push_back({ a, b, entries[a].z0, height, low.bx, low.by });
					}
				}
				a = b;
			}
			// tallest first; a column next to a taller one is the same tree (a thick trunk, a conifer's skirt)
			std::sort(columns.begin(), columns.end(), [](const Column& a, const Column& b) { return a.height > b.height; });
			const float                                                   nc = 128.0f * toLocal;
			auto                                                          nOf = [&](float v) { return static_cast<int>(std::floor(v / nc)); };
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> picked;
			for (std::uint32_t c = 0; c < columns.size(); ++c) {
				const auto& col = columns[c];
				const float r = std::max(200.0f * toLocal, 0.3f * col.height);
				const int   ring = static_cast<int>(std::ceil(r / nc));
				bool        near = false;
				for (int dx = -ring; dx <= ring && !near; ++dx) {
					for (int dy = -ring; dy <= ring && !near; ++dy) {
						auto it = picked.find(CellKey(nOf(col.bx) + dx, nOf(col.by) + dy));
						if (it == picked.end()) {
							continue;
						}
						for (auto o : it->second) {
							if (std::hypot(columns[o].bx - col.bx, columns[o].by - col.by) < r) {
								near = true;
								break;
							}
						}
					}
				}
				if (near) {
					continue;
				}
				picked[CellKey(nOf(col.bx), nOf(col.by))].push_back(c);
				for (std::size_t k = col.first; k < col.last; ++k) {
					auto& u = units[entries[k].unit];
					if (u.z0 <= col.ground + std::max(0.05f * (u.T - u.G), 16.0f * toLocal)) {
						u.trunk = true;  // its ground-level pieces
					}
				}
			}
		}

		// trunk lookup by base position
		const float                                                   tg = 256.0f * toLocal;
		auto                                                          tOf = [&](float v) { return static_cast<int>(std::floor(v / tg)); };
		std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> trunkGrid;
		for (std::uint32_t i = 0; i < units.size(); ++i) {
			if (units[i].trunk) {
				trunkGrid[CellKey(tOf(units[i].bx), tOf(units[i].by))].push_back(i);
			}
		}

		// A billboard with a 3D trunk standing under it is that trunk's crown (hybrid tree LOD).
		std::vector<int> crownOf(units.size(), -1);  // billboard unit -> trunk unit
		for (std::uint32_t i = 0; i < units.size(); ++i) {
			const auto& u = units[i];
			if (u.bb < 0 || trunkGrid.empty()) {
				continue;
			}
			float best = 1e30f;
			for (int gx = tOf(u.a0); gx <= tOf(u.a1); ++gx) {
				for (int gy = tOf(u.b0); gy <= tOf(u.b1); ++gy) {
					auto it = trunkGrid.find(CellKey(gx, gy));
					if (it == trunkGrid.end()) {
						continue;
					}
					for (auto j : it->second) {
						const auto& tr = units[j];
						if (tr.bx < u.a0 || tr.bx > u.a1 || tr.by < u.b0 || tr.by > u.b1) {
							continue;
						}
						if (tr.z0 >= u.z0 - 0.1f * (u.z1 - tr.z0)) {
							continue;  // standing beside it, not under it
						}
						// a crown is centred on its trunk; a neighbour uphill only overlaps it
						const float d = std::hypot(tr.bx - u.Ca(), tr.by - u.Cb());
						if (d > 0.2f * std::max(u.a1 - u.a0, u.b1 - u.b0)) {
							continue;
						}
						if (d < best) {
							best = d;
							crownOf[i] = static_cast<int>(j);
						}
					}
				}
			}
		}

		// feet: trunks and free-standing billboards; pieces of one base (crossed trunk cards) merge
		struct Foot
		{
			double bx = 0, by = 0;
			int    count = 0;
			float  ground = 1e30f, top = -1e30f, hl = -1e30f;  // hl: highest local top, then height above ground
			bool   trunk = false;
		};
		std::vector<std::uint32_t> footUnits;
		for (std::uint32_t i = 0; i < units.size(); ++i) {
			if (units[i].trunk || (units[i].bb >= 0 && crownOf[i] < 0)) {
				footUnits.push_back(i);
			}
		}
		std::vector<Foot> feet;
		{
			const float fr = 160.0f * toLocal;
			auto        fOf = [&](float v) { return static_cast<int>(std::floor(v / fr)); };
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
			for (std::uint32_t k = 0; k < footUnits.size(); ++k) {
				const auto& u = units[footUnits[k]];
				grid[CellKey(fOf(u.bx), fOf(u.by))].push_back(k);
			}
			DSU fs(footUnits.size());
			for (std::uint32_t k = 0; k < footUnits.size(); ++k) {
				const auto& A = units[footUnits[k]];
				const int   gx = fOf(A.bx), gy = fOf(A.by);
				for (int dx = -1; dx <= 1; ++dx) {
					for (int dy = -1; dy <= 1; ++dy) {
						auto it = grid.find(CellKey(gx + dx, gy + dy));
						if (it == grid.end()) {
							continue;
						}
						for (auto l : it->second) {
							if (l <= k) {
								continue;
							}
							const auto& B = units[footUnits[l]];
							const float r = std::clamp(0.05f * std::max(A.T - A.G, B.T - B.G), 24.0f * toLocal, fr);
							if (std::hypot(A.bx - B.bx, A.by - B.by) <= r && std::fabs(A.z0 - B.z0) <= r) {
								fs.Unite(k, l);
							}
						}
					}
				}
			}
			std::unordered_map<std::uint32_t, int> rootToFoot;
			for (std::uint32_t k = 0; k < footUnits.size(); ++k) {
				auto [it, inserted] = rootToFoot.try_emplace(fs.Find(k), static_cast<int>(feet.size()));
				if (inserted) {
					feet.emplace_back();
				}
				auto& f = feet[it->second];
				auto& u = units[footUnits[k]];
				u.foot = it->second;
				f.bx += u.bx;
				f.by += u.by;
				f.count++;
				f.ground = std::min(f.ground, u.z0);
				f.top = std::max(f.top, u.z1);
				f.hl = std::max(f.hl, u.T);
				f.trunk |= u.trunk;
			}
			for (auto& f : feet) {
				f.bx /= f.count;
				f.by /= f.count;
				f.hl -= f.ground;
			}
		}
		for (std::uint32_t i = 0; i < units.size(); ++i) {
			if (crownOf[i] >= 0) {
				units[i].foot = units[crownOf[i]].foot;
				out.attachedCrowns++;
			}
		}

		// every other piece joins the nearest foot whose crown can reach it
		if (!feet.empty()) {
			const float C = 512.0f * toLocal;
			auto        cOf = [&](double v) { return static_cast<int>(std::floor(v / C)); };
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
			float                                                         rMax = 0.0f;
			auto reach = [&](const Foot& f) { return std::clamp(0.75f * f.hl, 64.0f * toLocal, std::max(0.5f * maxW, 64.0f * toLocal)); };
			for (std::uint32_t k = 0; k < feet.size(); ++k) {
				grid[CellKey(cOf(feet[k].bx), cOf(feet[k].by))].push_back(k);
				rMax = std::max(rMax, reach(feet[k]));
			}
			const int ring = std::min(4, static_cast<int>(std::ceil(rMax / C)));
			for (auto& u : units) {
				if (u.foot >= 0 || u.bb >= 0) {
					continue;
				}
				const float ca = u.Ca(), cb = u.Cb();
				const int   gx = cOf(ca), gy = cOf(cb);
				float       best = 1e30f;
				for (int dx = -ring; dx <= ring; ++dx) {
					for (int dy = -ring; dy <= ring; ++dy) {
						auto it = grid.find(CellKey(gx + dx, gy + dy));
						if (it == grid.end()) {
							continue;
						}
						for (auto k : it->second) {
							const auto& f = feet[k];
							const float d = static_cast<float>(std::hypot(ca - f.bx, cb - f.by));
							const float tol = std::max(0.05f * f.hl, 16.0f * toLocal);
							// A piece of a mixed shape joins only above the lower trunk: there it is a leaf,
							// down at the foot it may be a fence or a wall beside the tree.
							const float floor = u.trusted ? f.ground - tol : f.ground + 0.1f * f.hl;
							if (d <= reach(f) && d < best && u.z0 >= floor) {
								best = d;
								u.foot = static_cast<int>(k);
							}
						}
					}
				}
			}
		}

		// emit the feet
		std::vector<std::vector<std::uint32_t>> footMembers(feet.size());
		for (std::uint32_t i = 0; i < units.size(); ++i) {
			if (units[i].foot >= 0) {
				footMembers[units[i].foot].push_back(i);
				feet[units[i].foot].top = std::max(feet[units[i].foot].top, units[i].z1);
			}
		}
		for (std::uint32_t k = 0; k < feet.size(); ++k) {
			const auto& f = feet[k];
			const float h = f.top - f.ground;
			if (h < minH) {
				continue;  // shrubs and ground cover stay still
			}
			const auto fa = static_cast<float>(f.bx), fb = static_cast<float>(f.by);
			const auto tree = addTree(at(fa, fb, f.ground), rndAt(fa, fb), scaleFor(h));
			for (auto i : footMembers[k]) {
				const auto& u = units[i];
				if (u.bb >= 0) {
					emitBillboard(accepted[u.bb], f.ground, h, tree);
				} else if (emit(parts[u.part].comp, f.ground, h, tree, 0.0f, 0.0f, 0.0f, !u.trunk)) {
					out.fieldParts++;
				}
			}
			if (f.trunk && movedSinceTree) {
				out.trunks++;
			}
			endTree();
		}

		// crowns with no trunk in reach: nearby pieces grouped, each group bending from its own base
		{
			std::vector<std::uint32_t> loose;
			for (std::uint32_t i = 0; i < units.size(); ++i) {
				if (units[i].foot < 0 && units[i].bb < 0 && units[i].trusted) {  // mixed shapes: no trunk, no sway
					loose.push_back(i);
				}
			}
			const float lc = 256.0f * toLocal;
			const float capW = std::min(maxW, 1500.0f * toLocal);
			auto        lOf = [&](float v) { return static_cast<int>(std::floor(v / lc)); };
			std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
			for (std::uint32_t k = 0; k < loose.size(); ++k) {
				grid[CellKey(lOf(units[loose[k]].Ca()), lOf(units[loose[k]].Cb()))].push_back(k);
			}
			DSU              ls(loose.size());
			std::vector<Box> lb(loose.size());
			for (std::uint32_t k = 0; k < loose.size(); ++k) {
				const auto& u = units[loose[k]];
				lb[k] = { u.a0, u.a1, u.b0, u.b1, 0.0f };
			}
			for (std::uint32_t k = 0; k < loose.size(); ++k) {
				const auto& A = units[loose[k]];
				const int   gx = lOf(A.Ca()), gy = lOf(A.Cb());
				// leaf cards of one crown needn't touch: close is enough (a fraction of the tree's height)
				const float tol = std::clamp(0.2f * (A.T - A.G), 32.0f * toLocal, lc);
				for (int dx = -1; dx <= 1; ++dx) {
					for (int dy = -1; dy <= 1; ++dy) {
						auto it = grid.find(CellKey(gx + dx, gy + dy));
						if (it == grid.end()) {
							continue;
						}
						for (auto l : it->second) {
							if (l <= k) {
								continue;
							}
							const auto& B = units[loose[l]];
							if (A.a0 - tol > B.a1 || B.a0 - tol > A.a1 || A.b0 - tol > B.b1 || B.b0 - tol > A.b1) {
								continue;
							}
							const auto ra = ls.Find(k), rb = ls.Find(l);
							if (ra == rb) {
								continue;
							}
							const Box m{ std::min(lb[ra].a0, lb[rb].a0), std::max(lb[ra].a1, lb[rb].a1), std::min(lb[ra].b0, lb[rb].b0),
								std::max(lb[ra].b1, lb[rb].b1), 0.0f };
							if (std::max(m.a1 - m.a0, m.b1 - m.b0) > capW) {
								continue;
							}
							ls.Unite(ra, rb);
							lb[ls.Find(ra)] = m;
						}
					}
				}
			}
			struct Crown
			{
				std::vector<std::uint32_t> members;
				float                      z0 = 1e30f, G = 1e30f, T = -1e30f;
			};
			std::unordered_map<std::uint32_t, Crown> crowns;
			for (std::uint32_t k = 0; k < loose.size(); ++k) {
				auto&       c = crowns[ls.Find(k)];
				const auto& u = units[loose[k]];
				c.members.push_back(loose[k]);
				c.z0 = std::min(c.z0, u.z0);
				c.G = std::min(c.G, u.G);
				c.T = std::max(c.T, u.T);
			}
			for (auto& [root, c] : crowns) {
				const float hl = c.T - c.G;
				if (hl < minH) {
					continue;  // shrubs and ground cover stay still
				}
				const auto& b = lb[root];
				const float ca = 0.5f * (b.a0 + b.a1), cb = 0.5f * (b.b0 + b.b1);
				const auto tree = addTree(at(ca, cb, c.z0), rndAt(ca, cb), scaleFor(hl));
				for (auto i : c.members) {
					if (emit(parts[units[i].part].comp, c.z0, hl, tree, 0.0f, 0.0f, 0.0f, true)) {
						out.fieldParts++;
					}
				}
				if (movedSinceTree) {
					out.looseCrowns++;
				}
				endTree();
			}
		}
		finish();
		return out;
	}

	std::vector<ZBox> Slices(const float* a_xyz, std::size_t a_count)
	{
		constexpr int kN = 64;
		if (a_count == 0) {
			return {};
		}
		float zmin = a_xyz[2], zmax = a_xyz[2];
		for (std::size_t i = 1; i < a_count; ++i) {
			zmin = std::min(zmin, a_xyz[i * 3 + 2]);
			zmax = std::max(zmax, a_xyz[i * 3 + 2]);
		}
		std::array<ZBox, kN> bins;
		bins.fill({ 1e30f, -1e30f, 1e30f, -1e30f, 1e30f, -1e30f });
		const float h = std::max((zmax - zmin) / kN, 1e-3f);
		for (std::size_t i = 0; i < a_count; ++i) {
			const float* v = a_xyz + i * 3;
			auto&        b = bins[std::clamp(static_cast<int>((v[2] - zmin) / h), 0, kN - 1)];
			b = { std::min(b.z0, v[2]), std::max(b.z1, v[2]), std::min(b.x0, v[0]), std::max(b.x1, v[0]), std::min(b.y0, v[1]), std::max(b.y1, v[1]) };
		}
		std::vector<ZBox> out;
		for (const auto& b : bins) {
			if (b.x0 <= b.x1) {
				out.push_back(b);
			}
		}
		for (std::size_t i = 0; i + 1 < out.size(); ++i) {
			auto&       a = out[i];
			const auto& n = out[i + 1];
			a = { a.z0, n.z0, std::min(a.x0, n.x0), std::max(a.x1, n.x1), std::min(a.y0, n.y0), std::max(a.y1, n.y1) };
		}
		return out;
	}

	bool StandsLikeTree(const ZBox* a_boxes, std::size_t a_count)
	{
		if (a_count == 0) {
			return true;  // nothing to judge: leave it as it was
		}
		const auto width = [](const float (&r)[4]) { return std::max(r[1] - r[0], r[3] - r[2]); };
		const auto grow = [](float (&r)[4], const ZBox& b) {
			r[0] = std::min(r[0], b.x0);
			r[1] = std::max(r[1], b.x1);
			r[2] = std::min(r[2], b.y0);
			r[3] = std::max(r[3], b.y1);
		};
		float zmin = 1e30f, zmax = -1e30f, all[4] = { 1e30f, -1e30f, 1e30f, -1e30f };
		for (std::size_t i = 0; i < a_count; ++i) {
			zmin = std::min(zmin, a_boxes[i].z0);
			zmax = std::max(zmax, a_boxes[i].z1);
			grow(all, a_boxes[i]);
		}
		const float h = zmax - zmin;
		if (!(h > 1.0f)) {
			return true;
		}
		float narrowest = 1e30f;
		for (int band = 0; band < 10; ++band) {  // 3% bands over the lowest 30%
			const float lo = zmin + 0.03f * band * h, hi = lo + 0.03f * h;
			float       r[4] = { 1e30f, -1e30f, 1e30f, -1e30f };
			for (std::size_t i = 0; i < a_count; ++i) {
				if (a_boxes[i].z0 <= hi && a_boxes[i].z1 >= lo) {
					grow(r, a_boxes[i]);
				}
			}
			if (r[0] <= r[1]) {
				narrowest = std::min(narrowest, width(r));
			}
		}
		return narrowest < 0.55f * width(all) && narrowest < 0.5f * h;
	}

	void BendLine(float a_stiffness, float a_exponent, float& a_a, float& a_b)
	{
		const float stiff = std::clamp(a_stiffness, 0.0f, 0.99f);
		const float e = std::max(a_exponent, 0.05f);
		// weighted least squares, weight u: the crown, where the leaves are, counts most
		double sw = 0, su = 0, sg = 0, suu = 0, sug = 0;
		for (int i = 0; i < 32; ++i) {
			const double u = (i + 0.5) / 32.0;
			const double g = std::pow(std::clamp((u - stiff) / (1.0 - stiff), 0.0, 1.0), e);
			sw += u;
			su += u * u;
			sg += u * g;
			suu += u * u * u;
			sug += u * u * g;
		}
		const double a = (sw * sug - su * sg) / (sw * suu - su * su);
		a_a = static_cast<float>(a);
		a_b = static_cast<float>((sg - a * su) / sw);
	}
}
