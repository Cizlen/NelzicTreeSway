// Off-Windows check of the LOD tree detector: g++ -std=c++20 -O2 -I../src analyze_test.cpp ../src/Analyze.cpp
#include "Analyze.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>

namespace
{
	struct Builder
	{
		std::vector<float>         p;  // xyz
		std::vector<std::uint16_t> idx;

		std::uint16_t Add(float x, float y, float z)
		{
			p.insert(p.end(), { x, y, z });
			return static_cast<std::uint16_t>(p.size() / 3 - 1);
		}
		// upright quad centred at (cx,cy) facing along angle a, width w, height h, foot z0
		std::pair<int, int> Quad(float cx, float cy, float a, float w, float h, float z0)
		{
			const float dx = std::cos(a) * w * 0.5f, dy = std::sin(a) * w * 0.5f;
			const int   first = static_cast<int>(p.size() / 3);
			auto        v0 = Add(cx - dx, cy - dy, z0), v1 = Add(cx + dx, cy + dy, z0);
			auto        v2 = Add(cx + dx, cy + dy, z0 + h), v3 = Add(cx - dx, cy - dy, z0 + h);
			idx.insert(idx.end(), { v0, v1, v2, v0, v2, v3 });
			return { first, 4 };
		}
		std::pair<int, int> FlatQuad(float cx, float cy, float w, float z)
		{
			const int first = static_cast<int>(p.size() / 3);
			auto      v0 = Add(cx - w / 2, cy - w / 2, z), v1 = Add(cx + w / 2, cy - w / 2, z);
			auto      v2 = Add(cx + w / 2, cy + w / 2, z), v3 = Add(cx - w / 2, cy + w / 2, z);
			idx.insert(idx.end(), { v0, v1, v2, v0, v2, v3 });
			return { first, 4 };
		}
		// 3D trunk: a closed square prism (four welded sides), so it is no flat card
		std::pair<int, int> Prism(float cx, float cy, float w, float z0, float z1)
		{
			const int first = static_cast<int>(p.size() / 3);
			const float hw = w / 2;
			const float xs[4] = { -hw, hw, hw, -hw }, ys[4] = { -hw, -hw, hw, hw };
			for (int i = 0; i < 4; ++i) Add(cx + xs[i], cy + ys[i], z0);
			for (int i = 0; i < 4; ++i) Add(cx + xs[i], cy + ys[i], z1);
			for (int i = 0; i < 4; ++i) {
				auto a = static_cast<std::uint16_t>(first + i), b2 = static_cast<std::uint16_t>(first + (i + 1) % 4);
				auto c = static_cast<std::uint16_t>(a + 4), d = static_cast<std::uint16_t>(b2 + 4);
				idx.insert(idx.end(), { a, b2, d, a, d, c });
			}
			return { first, 8 };
		}
		// small tilted leaf card, lowest corner at z
		std::pair<int, int> Leaf(float cx, float cy, float z)
		{
			const int first = static_cast<int>(p.size() / 3);
			auto q0 = Add(cx - 60, cy, z), q1 = Add(cx + 60, cy, z + 40), q2 = Add(cx + 60, cy + 70, z + 160), q3 = Add(cx - 60, cy + 70, z + 120);
			idx.insert(idx.end(), { q0, q1, q2, q0, q2, q3 });
			return { first, 4 };
		}
		std::pair<int, int> Rock(float cx, float cy, float r)  // bumpy 8x8 grid, connected
		{
			const int first = static_cast<int>(p.size() / 3);
			for (int j = 0; j < 8; ++j)
				for (int i = 0; i < 8; ++i)
					Add(cx + (i - 4) * r / 4, cy + (j - 4) * r / 4, 100.0f * std::sin(i * 1.3f) * std::cos(j * 0.7f));
			for (int j = 0; j < 7; ++j)
				for (int i = 0; i < 7; ++i) {
					auto a = static_cast<std::uint16_t>(first + j * 8 + i);
					idx.insert(idx.end(), { a, static_cast<std::uint16_t>(a + 1), static_cast<std::uint16_t>(a + 9), a, static_cast<std::uint16_t>(a + 9), static_cast<std::uint16_t>(a + 8) });
				}
			return { first, 64 };
		}

		Analyze::Shape MakeShape(bool half) const
		{
			Analyze::Shape in;
			in.stride = half ? 16 : 28;
			in.fullPrecision = !half;
			in.vertexCount = static_cast<std::uint32_t>(p.size() / 3);
			in.vertices.assign(static_cast<std::size_t>(in.vertexCount) * in.stride, 0);
			for (std::uint32_t i = 0; i < in.vertexCount; ++i) {
				auto* v = in.vertices.data() + static_cast<std::size_t>(i) * in.stride;
				if (half) {
					for (int k = 0; k < 3; ++k) {
						// crude float->half for test values (normal range only)
						float    f = p[i * 3 + k];
						uint32_t b;
						std::memcpy(&b, &f, 4);
						uint16_t s = (b >> 16) & 0x8000;
						int      e = ((b >> 23) & 0xFF) - 127 + 15;
						uint16_t m = (b >> 13) & 0x3FF;
						uint16_t hh = f == 0.0f ? 0 : static_cast<uint16_t>(s | (e << 10) | m);
						std::memcpy(v + k * 2, &hh, 2);
					}
				} else {
					std::memcpy(v, &p[i * 3], 12);
				}
			}
			in.indices = idx;
			return in;
		}
		Analyze::Input Make(bool half) const
		{
			Analyze::Input in;
			in.shapes.push_back(MakeShape(half));
			return in;
		}
	};

	std::set<std::uint32_t> Moved(const Analyze::Result& r)
	{
		std::set<std::uint32_t> s;
		for (auto& m : r.movers[0]) s.insert(m.vid);
		return s;
	}
}

int main()
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	for (bool half : { false, true }) {
		Builder b;
		auto    crossA = b.Quad(1000, 1000, 0.0f, 600, 1400, 0);  // crossed pair -> tree
		auto    crossB = b.Quad(1000, 1000, 1.5708f, 600, 1400, 0);
		auto    top = b.FlatQuad(1000, 1000, 300, 900);          // crown card -> joins the tree
		auto    single = b.Quad(4000, 0, 0.7f, 500, 1200, 50);    // lone billboard -> tree
		auto    wall = b.Quad(-3000, 0, 0.0f, 3000, 600, 0);      // wide wall -> rejected
		auto    tiny = b.Quad(8000, 8000, 0.0f, 50, 100, 0);      // too small -> rejected
		auto    rock = b.Rock(-6000, -6000, 2000);                // connected, bumpy -> rejected
		auto    roof = b.FlatQuad(-9000, 0, 800, 500);            // lone flat card -> rejected

		auto r = Analyze::Run(b.Make(half));
		auto s = Moved(r);
		auto has = [&](std::pair<int, int> q, int expect) {
			int c = 0;
			for (int i = 0; i < q.second; ++i) c += static_cast<int>(s.count(q.first + i));
			return c == expect;
		};
		std::printf("%s: components=%u cards=%u trees=%u single=%u movers=%zu\n", half ? "half" : "full",
			r.components, r.cards, r.trees, r.singleCardTrees, r.MoverCount());
		assert(r.trees == 2);
		assert(r.singleCardTrees == 1);
		assert(has(crossA, 2) && has(crossB, 2));  // top two verts of each move, feet stay
		assert(has(top, 4));
		assert(has(single, 2));
		assert(has(wall, 0) && has(tiny, 0) && has(rock, 0) && has(roof, 0));
		for (auto& m : r.movers[0]) {
			assert(m.Bend() > 0.0f && m.Bend() <= 1.0f);
			assert(r.Tree(m).rnd >= 0.0f && r.Tree(m).rnd < 1.0f);
			assert(r.Tree(m).scale >= 0.5f && r.Tree(m).scale <= 1.6f);
			assert(m.Radial() >= 0.0f && m.Radial() <= 1.0f);
			assert(m.Billboard());  // only billboard cards here
		}
		// both cards of the crossed tree share one random value and anchor
		float rnd = -1;
		for (auto& m : r.movers[0])
			if (m.vid < 12) {
				if (rnd < 0) rnd = r.Tree(m).rnd;
				assert(r.Tree(m).rnd == rnd);
				assert(std::fabs(r.Tree(m).anchor[0] - 1000) < 1 && std::fabs(r.Tree(m).anchor[1] - 1000) < 1 && std::fabs(r.Tree(m).anchor[2]) < 1);
			}
	}

	// scaled shape: same geometry at world scale 2 (local units halved) still detected
	{
		Builder b;
		b.Quad(500, 500, 0.0f, 300, 700, 0);
		b.Quad(500, 500, 1.5708f, 300, 700, 0);
		auto in = b.Make(false);
		in.worldScale = 2.0f;
		auto r = Analyze::Run(in);
		assert(r.trees == 1);
		in.worldScale = 0.1f;  // now only 70 world units tall -> rejected
		assert(Analyze::Run(in).trees == 0);
	}
	// DynDOLOD "treepassthru": every upright card is a tree, even a wide lone one
	{
		Builder b;
		b.Quad(0, 0, 0.0f, 2400, 1000, 0);
		auto in = b.Make(false);
		assert(Analyze::Run(in).trees == 0);  // too wide for a lone card normally
		in.params.trustCards = true;
		assert(Analyze::Run(in).trees == 1);
	}
	// Four cards standing in a square (a box around the trunk), each touching its neighbours at the
	// corners: one tree, not four, all sharing one anchor at the square's centre.
	{
		Builder b;
		const float w = 800, h = 1600;
		b.Quad(0, -w / 2, 0.0f, w, h, 0);
		b.Quad(0, w / 2, 0.0f, w, h, 0);
		b.Quad(-w / 2, 0, 1.5708f, w, h, 0);
		b.Quad(w / 2, 0, 1.5708f, w, h, 0);
		auto r = Analyze::Run(b.Make(false));
		std::printf("square: trees=%u parts=%u movers=%zu\n", r.trees, r.parts, r.MoverCount());
		assert(r.trees == 1 && r.parts == 4 && r.MoverCount() == 8);
		for (auto& m : r.movers[0]) {
			assert(std::fabs(r.Tree(m).anchor[0]) < 1 && std::fabs(r.Tree(m).anchor[1]) < 1);
		}
	}
	// Crossed cards shifted off-centre (DynDOLOD "Adjust", e.g. 180 units on a 1850-wide card): one tree.
	{
		Builder b;
		b.Quad(180, 0, 0.0f, 1850, 5190, 0);
		b.Quad(0, 0, 1.5708f, 1750, 5180, 0);
		auto r = Analyze::Run(b.Make(false));
		std::printf("offset cross: trees=%u parts=%u\n", r.trees, r.parts);
		assert(r.trees == 1 && r.parts == 2);
	}
	// Crossed cards welded into one mesh (they share the centre-line vertices): not flat, so only
	// a tree-only shape takes it, as a piece bending from the ground.
	{
		Builder b;
		auto v0 = b.Add(-300, 0, 0), v1 = b.Add(300, 0, 0), v2 = b.Add(300, 0, 1400), v3 = b.Add(-300, 0, 1400);
		auto c0 = b.Add(0, 0, 0), c1 = b.Add(0, 0, 1400), w0 = b.Add(0, -300, 0), w1 = b.Add(0, 300, 0), w2 = b.Add(0, 300, 1400),
			 w3 = b.Add(0, -300, 1400);
		b.idx.insert(b.idx.end(), { v0, c0, c1, v0, c1, v3, c0, v1, v2, c0, v2, c1, w0, c0, c1, w0, c1, w3, c0, w1, w2, c0, w2, c1 });
		auto in = b.Make(false);
		assert(Analyze::Run(in).trees == 0);
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("welded cross: trees=%u pieces=%u movers=%zu\n", r.trees, r.fieldParts, r.MoverCount());
		assert(r.fieldParts == 1 && r.MoverCount() == 5);  // the five top vertices
	}
	// 3D-ish tree LOD in a tree-only shape: a thin trunk and a crown of small tilted cards. The crown
	// bends from the trunk's foot (the local ground), so low crown cards move less than high ones.
	{
		Builder b;
		b.Quad(0, 0, 0.0f, 60, 1200, 0);  // trunk
		b.Quad(0, 0, 1.5708f, 60, 1200, 0);
		int crownFirst = static_cast<int>(b.p.size() / 3);
		for (int i = 0; i < 24; ++i) {  // tilted leaf cards around the crown
			const float a = i * 0.7f, r = 150.0f + 12.0f * i, z = 500.0f + 30.0f * i;
			const float cx = r * std::cos(a), cy = r * std::sin(a);
			auto q0 = b.Add(cx - 60, cy, z), q1 = b.Add(cx + 60, cy, z + 40), q2 = b.Add(cx + 60, cy + 70, z + 160), q3 = b.Add(cx - 60, cy + 70, z + 120);
			b.idx.insert(b.idx.end(), { q0, q1, q2, q0, q2, q3 });
		}
		auto in = b.Make(false);
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("3D crown: trees=%u pieces=%u movers=%zu\n", r.trees, r.fieldParts, r.MoverCount());
		assert(r.trees == 1 && r.fieldParts == 24);  // the trunk is a crossed billboard; 24 crown pieces
		float lowBend = 2, highBend = -1;
		for (auto& m : r.movers[0]) {
			assert(std::fabs(r.Tree(m).anchor[2]) < 1);  // foot at the trunk's base
			if (static_cast<int>(m.vid) >= crownFirst) {
				assert(!m.Billboard() && m.Radial() > 0.0f);  // 3D crown pieces: flagged as canopy, wobble by height
				lowBend = std::min(lowBend, m.Bend());
				highBend = std::max(highBend, m.Bend());
			}
		}
		assert(lowBend > 0.3f && lowBend < 0.5f && highBend > 0.9f);
	}
	// A dense row of touching crowns never chains into one giant "tree": each stays within maxTreeWidth.
	{
		Builder b;
		for (int i = 0; i < 20; ++i) {
			b.Quad(i * 900.0f, 0, 0.0f, 1000, 1500, 0);  // each overlaps the next by 100
			b.Quad(i * 900.0f, 0, 1.5708f, 1000, 1500, 0);
		}
		auto in = b.Make(false);
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("forest row: trees=%u\n", r.trees);
		assert(r.trees == 20);  // neighbours touch, but together they are wider than one billboard
	}
	// Mixed shape: two wide wall cards meeting at a corner, with a roof on top, are not a tree.
	{
		Builder b;
		b.Quad(0, 0, 0.0f, 2000, 500, 0);
		b.Quad(1000, 1000, 1.5708f, 2000, 500, 0);
		b.FlatQuad(500, 500, 1800, 450);
		assert(Analyze::Run(b.Make(false)).trees == 0);
	}
	// --- regressions: one tree, one foot ------------------------------------------------------------
	// 3D tree LOD split over two shapes of one block (bark trunk in one, leaf atlas crown in the other).
	// Analysed together, the crown rides on the trunk: same anchor, same random phase, and at the
	// same height trunk and crown bend the same, so the leaves never separate from the trunk.
	{
		Builder bark, leaves;
		bark.Prism(0, 0, 80, 0, 1300);
		for (int i = 0; i < 24; ++i) {
			const float a = i * 0.7f, r = 120.0f + 10.0f * i;
			leaves.Leaf(r * std::cos(a), r * std::sin(a), 450.0f + 30.0f * i);
		}
		Analyze::Input in;
		in.shapes.push_back(bark.MakeShape(false));
		in.shapes.push_back(leaves.MakeShape(false));
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("split 3D tree: trunks=%u pieces=%u movers=%zu+%zu loose=%u\n", r.trunks, r.fieldParts, r.movers[0].size(), r.movers[1].size(),
			r.looseCrowns);
		assert(r.trunks == 1 && r.looseCrowns == 0 && r.fieldParts == 25);
		assert(r.movers[0].size() == 4 && r.movers[1].size() > 80);  // the trunk's top ring, and the leaves
		const auto& ref = r.movers[0][0];
		for (const auto* list : { &r.movers[0], &r.movers[1] }) {
			for (auto& m : *list) {
				assert(r.Tree(m).rnd == r.Tree(ref).rnd && r.Tree(m).scale == r.Tree(ref).scale);
				assert(std::fabs(r.Tree(m).anchor[0]) < 1 && std::fabs(r.Tree(m).anchor[1]) < 1 && std::fabs(r.Tree(m).anchor[2]) < 1);
			}
		}
		// bend is height above the shared ground over the shared height
		const float h = 450.0f + 30.0f * 23 + 160.0f;
		for (auto& m : r.movers[1]) {
			assert(std::fabs(m.Bend() - m.pos[2] / h) < 1e-3f);
		}
		assert(std::fabs(r.movers[0][0].Bend() - 1300.0f / h) < 1e-3f);

		// The crown on its own (its trunk in a shape that doesn't sway): it bends from its own base,
		// so it stays attached to the still trunk.
		Analyze::Input alone;
		alone.shapes.push_back(leaves.MakeShape(false));
		alone.params.trustCards = true;
		auto ra = Analyze::Run(alone);
		std::printf("crown alone: loose=%u trunks=%u movers=%zu\n", ra.looseCrowns, ra.trunks, ra.MoverCount());
		assert(ra.MoverCount() > 80);
		float lowest = 2;
		for (auto& m : ra.movers[0]) {
			lowest = std::min(lowest, m.Bend());
			assert(m.tree == ra.movers[0][0].tree);  // one crown, one tree: no seams inside it
		}
		assert(lowest < 0.1f);  // pinned at its own base
	}
	// Hybrid LOD: a 3D trunk under a crossed billboard crown. The crown hangs on the trunk's foot and
	// bends from the ground, so the trunk top and the crown's bottom move together.
	{
		Builder b;
		b.Prism(0, 0, 60, 0, 700);
		b.Quad(0, 0, 0.0f, 700, 1000, 500);
		b.Quad(0, 0, 1.5708f, 700, 1000, 500);
		auto in = b.Make(false);
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("hybrid: trees=%u attached=%u trunks=%u movers=%zu\n", r.trees, r.attachedCrowns, r.trunks, r.MoverCount());
		assert(r.trees == 1 && r.attachedCrowns == 1 && r.trunks == 1);
		for (auto& m : r.movers[0]) {
			assert(std::fabs(r.Tree(m).anchor[2]) < 1);                          // the trunk's foot, not the crown's bottom
			assert(std::fabs(m.Bend() - m.pos[2] / 1500.0f) < 1e-3f);  // all bend from the ground
		}
		assert(r.MoverCount() == 4 + 8);  // trunk top ring, and all eight crown corners (the bottom ones too)
	}
	// The log case: 3D trunks in a bark-textured shape (trusted), their crowns in an "objpassthru"
	// shape with the LOD atlas (not trusted, it also holds rocks and walls). The whole crown, cards and
	// small tilted pieces alike, must sway with its trunk; the wall and rock beside it stay still.
	{
		Builder bark, mixed;
		bark.Prism(0, 0, 80, 0, 1300);
		std::vector<std::pair<int, int>> crown;
		for (int i = 0; i < 12; ++i) {
			const float a = i * 0.7f, r = 120.0f + 10.0f * i;
			crown.push_back(mixed.Leaf(r * std::cos(a), r * std::sin(a), 450.0f + 30.0f * i));                 // tilted piece
			crown.push_back(mixed.Quad(r * std::cos(a + 3), r * std::sin(a + 3), a, 150, 200, 500.0f + 30.0f * i));  // upright card
		}
		auto wall = mixed.Quad(400, 0, 1.5708f, 600, 300, 0);  // a low wall right beside the trunk
		auto rock = mixed.Rock(3000, 3000, 800);
		Analyze::Input in;
		in.shapes.push_back(bark.MakeShape(false));
		in.shapes.push_back(mixed.MakeShape(false));
		in.shapes[0].trusted = true;
		auto r = Analyze::Run(in);
		std::set<std::uint32_t> moved;
		for (auto& m : r.movers[1]) {
			moved.insert(m.vid);
			assert(std::fabs(r.Tree(m).anchor[0]) < 1 && std::fabs(r.Tree(m).anchor[2]) < 1);  // on the trunk's foot
		}
		int still = 0;
		for (auto& q : crown) {
			int c = 0;
			for (int i = 0; i < q.second; ++i) c += static_cast<int>(moved.count(q.first + i));
			still += c == 0;
		}
		std::printf("crown in mixed shape: trunks=%u pieces=%u movers=%zu+%zu still crown pieces=%d\n", r.trunks, r.fieldParts, r.movers[0].size(),
			r.movers[1].size(), still);
		assert(r.trunks == 1 && r.looseCrowns == 0 && still == 0);
		for (auto q : { wall, rock }) {
			for (int i = 0; i < q.second; ++i) assert(!moved.count(q.first + i));
		}
		// Without the trunk shape the mixed shape keeps the old rule: no trusted trunk, no 3D crown.
		Analyze::Input alone;
		alone.shapes.push_back(mixed.MakeShape(false));
		assert(Analyze::Run(alone).fieldParts == 0);
	}
	// Two 3D trees side by side: every leaf follows its own trunk.
	{
		Builder b;
		b.Prism(0, 0, 80, 0, 1200);
		b.Prism(900, 0, 80, 0, 1200);
		std::vector<std::pair<int, float>> leafX;
		for (int i = 0; i < 12; ++i) {
			const float a = i * 0.9f;
			for (float cx : { 0.0f, 900.0f }) {
				auto q = b.Leaf(cx + 250 * std::cos(a), 250 * std::sin(a), 500.0f + 40.0f * i);
				leafX.push_back({ q.first, cx });
			}
		}
		auto in = b.Make(false);
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("two trees: trunks=%u loose=%u\n", r.trunks, r.looseCrowns);
		assert(r.trunks == 2 && r.looseCrowns == 0);
		for (auto& m : r.movers[0]) {
			for (auto& [first, cx] : leafX) {
				if (static_cast<int>(m.vid) >= first && static_cast<int>(m.vid) < first + 4) {
					assert(std::fabs(r.Tree(m).anchor[0] - cx) < 1);
				}
			}
		}
	}
	// Billboards on a slope beside a 3D trunk downhill: standing beside it is not standing on it.
	{
		Builder b;
		b.Prism(0, 0, 60, 0, 1200);
		b.Quad(300, 0, 0.0f, 700, 1200, 250);  // uphill billboard, its card spans over the trunk's axis
		b.Quad(300, 0, 1.5708f, 700, 1200, 250);
		auto in = b.Make(false);
		in.params.trustCards = true;
		auto r = Analyze::Run(in);
		std::printf("slope: trees=%u attached=%u\n", r.trees, r.attachedCrowns);
		assert(r.trees == 1 && r.attachedCrowns == 0);
		for (auto& m : r.movers[0]) {
			if (m.vid >= 8) {
				assert(std::fabs(r.Tree(m).anchor[2] - 250) < 1);  // its own foot
			}
		}
	}
	// Ground cover in a tree-only shape (short pieces, no tree around) stays still.
	{
		Builder b;
		for (int i = 0; i < 10; ++i) b.Leaf(i * 200.0f, 0, 0);
		auto in = b.Make(false);
		in.params.trustCards = true;
		assert(Analyze::Run(in).MoverCount() == 0);
	}
	// Stress: a block-sized forest split like DynDOLOD does it (trunks in one shape, ~60k leaf
	// vertices in another). Every tree must be found, and the analysis must stay quick.
	{
		Builder bark, leaves;
		int     n = 0;
		for (int gx = 0; gx < 20; ++gx) {
			for (int gy = 0; gy < 19; ++gy, ++n) {
				const float x = gx * 700.0f + (n * 37 % 200), y = gy * 700.0f + (n * 53 % 200), z = (gx + gy) * 40.0f;  // on a slope
				bark.Prism(x, y, 70, z, z + 1300);
				for (int i = 0; i < 39; ++i) {
					const float a = i * 0.7f, r = 100.0f + 6.0f * i;
					leaves.Leaf(x + r * std::cos(a), y + r * std::sin(a), z + 450.0f + 18.0f * i);
				}
			}
		}
		Analyze::Input in;
		in.shapes.push_back(bark.MakeShape(false));
		in.shapes.push_back(leaves.MakeShape(false));
		in.params.trustCards = true;
		const auto t0 = std::chrono::steady_clock::now();
		auto       r = Analyze::Run(in);
		const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		std::printf("stress: %zu verts, trunks=%u loose=%u movers=%zu in %.1f ms\n", leaves.p.size() / 3 + bark.p.size() / 3, r.trunks, r.looseCrowns,
			r.MoverCount(), ms);
		assert(r.trunks == static_cast<std::uint32_t>(n) && r.looseCrowns == 0);
	}
	{
		using B = Analyze::ZBox;
		// pine: flared roots, thin trunk, crown 900 wide from a third of its height
		const B pine[] = { { -50, 100, -60, 60, -60, 60 }, { 100, 500, -25, 25, -25, 25 }, { 500, 1500, -450, 450, -450, 450 } };
		assert(Analyze::StandsLikeTree(pine, 3));
		// wide oak, low branches from 15%; stocky Reach tree: trunk 40% of the crown, 35% of the height
		const B oak[] = { { 0, 180, -80, 80, -80, 80 }, { 180, 1200, -1200, 1200, -1200, 1200 } };
		assert(Analyze::StandsLikeTree(oak, 2));
		const B reach[] = { { 0, 200, -130, 130, -130, 130 }, { 200, 750, -320, 320, -320, 320 } };
		assert(Analyze::StandsLikeTree(reach, 2));
		// mossy rock, dirt cliff with grass, tent: as wide at the bottom as anywhere
		const B rock[] = { { 0, 60, -200, 200, -150, 150 }, { 60, 250, -180, 190, -140, 150 } };
		assert(!Analyze::StandsLikeTree(rock, 2));
		const B cliff[] = { { -420, 0, -700, 700, -300, 300 }, { 0, 380, -760, 760, -320, 320 } };
		assert(!Analyze::StandsLikeTree(cliff, 2));
		const B tent[] = { { 0, 2, -150, 150, -120, 120 }, { 2, 260, -140, 140, -110, 110 } };
		assert(!Analyze::StandsLikeTree(tent, 2));
		assert(Analyze::StandsLikeTree(nullptr, 0));  // unmeasured: unchanged

		// Slices: a low-poly trunk (rings 400 apart) has no gaps; a lone vertex under a wide pile
		// takes the pile's width, so it can't pass for a trunk.
		std::vector<float> trunk;
		for (float z : { 0.0f, 400.0f, 800.0f, 1200.0f }) {
			for (int k = 0; k < 8; ++k) {
				trunk.insert(trunk.end(), { 40.0f * std::cos(k * 0.785f), 40.0f * std::sin(k * 0.785f), z });
			}
		}
		for (int k = 0; k < 8; ++k) {
			trunk.insert(trunk.end(), { 500.0f * std::cos(k * 0.785f), 500.0f * std::sin(k * 0.785f), 1300.0f + 20.0f * k });
		}
		auto ts = Analyze::Slices(trunk.data(), trunk.size() / 3);
		for (std::size_t i = 0; i + 1 < ts.size(); ++i) {
			assert(ts[i].z1 == ts[i + 1].z0);
		}
		assert(Analyze::StandsLikeTree(ts.data(), ts.size()));
		std::vector<float> pile = { 0, 0, -53 };
		for (int k = 0; k < 40; ++k) {
			pile.insert(pile.end(), { 130.0f * std::cos(k * 0.157f), 130.0f * std::sin(k * 0.157f), -45.0f + 3.0f * (k % 30) });
		}
		auto ps = Analyze::Slices(pile.data(), pile.size() / 3);
		assert(!Analyze::StandsLikeTree(ps.data(), ps.size()));
	}
	{  // bend line: exact for a straight lean, and close at the top for the default curve
		float a = 0, b = 0;
		Analyze::BendLine(0.0f, 1.0f, a, b);
		assert(std::fabs(a - 1.0f) < 1e-4f && std::fabs(b) < 1e-4f);
		Analyze::BendLine(0.3f, 2.0f, a, b);
		std::printf("bend line (stiffness 0.3, exponent 2): %.3f u %+.3f, top %.3f\n", a, b, a + b);
		assert(a > 0.9f && a + b > 0.75f && a + b < 1.1f && b < 0.0f);
	}
	std::puts("all ok");
	return 0;
}
