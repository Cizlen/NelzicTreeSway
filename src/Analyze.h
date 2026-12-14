#pragma once

// Finds trees inside object-LOD shapes. Pure geometry, no game headers, so it runs on a worker
// thread and can be unit-tested off Windows (see test/).
//
// DynDOLOD tree LOD comes in several layouts, all handled:
//  - billboards: upright flat cards, crossed on one axis, crossed but shifted off-centre, or
//    standing in a square, sometimes with a flat card on top;
//  - 3D tree LOD: a trunk and a crown of many small cards at every angle, folded quads and welded
//    planes. The trunk often sits in a different shape from the crown (bark texture vs. the LOD
//    atlas), so all tree shapes of one LOD block are analysed together, as one input.
//  - hybrids: a 3D trunk under a billboard crown.
//
// Every tree gets one foot: one wind sample, one random phase and one ground height, shared by all
// its pieces in every shape. That keeps trunk, branches and leaves together while they sway.
// In mixed shapes (rocks, buildings and billboards in one mesh) only billboard trees sway.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Analyze
{
	struct Params
	{
		float minTreeHeight = 250.0f;     // world units
		float maxTreeHeight = 12000.0f;   // world units
		int   maxCardVertices = 24;       // a card bigger than this is not a billboard
		bool  acceptSingleCards = true;   // lone upright cards (no crossing partner)
		float singleCardMinAspect = 0.6f; // lone cards must be at least this tall relative to wide
		float referenceTreeHeight = 1500.0f;
		bool  trustCards = false;         // every shape holds only trees (same as Shape::trusted on all of them)
		float maxTreeWidth = 3500.0f;     // world units: parts never group into anything wider
		int   maxPartVertices = 4000;     // tree-only shapes: a connected piece bigger than this is not part of a tree
	};

	// One shape's vertex and index data. All shapes of one Input share one local space.
	struct Shape
	{
		std::vector<std::uint8_t>  vertices;  // raw vertex buffer bytes
		std::vector<std::uint16_t> indices;   // triangle list
		std::uint32_t              stride = 0;
		std::uint32_t              vertexCount = 0;
		bool                       fullPrecision = true;
		// Holds only trees (DynDOLOD "treepassthru", bark textures). Pieces of other shapes in the same
		// input sway only as billboards or as crown pieces of a trunk from a trusted shape.
		bool                       trusted = false;
	};

	struct Input
	{
		std::vector<Shape> shapes;
		float              up[3] = { 0.0f, 0.0f, 1.0f };  // world up expressed in the shapes' local space
		float              worldScale = 1.0f;             // the shapes' world scale
		Params             params;
	};

	// One moving vertex. Must match the HLSL struct in Shader.h (24 bytes).
	struct Mover
	{
		std::uint32_t vid;      // vertex index within its own shape
		float         pos[3];   // rest position, local space
		std::uint32_t weights;  // bend (low 16 bits) and radial (high 16 bits), 0..1 as unorm16
		std::uint32_t tree;     // index into Result::treeInfo

		float Bend() const { return static_cast<float>(weights & 0xFFFF) / 65535.0f; }
		float Radial() const { return static_cast<float>(weights >> 16) / 65535.0f; }
		bool  Billboard() const { return (weights >> 16) & 1; }  // lowest radial bit: a billboard card, not a 3D crown piece
	};
	static_assert(sizeof(Mover) == 24);

	// One tree, shared by all its moving vertices in every shape. Must match Shader.h (32 bytes).
	struct TreeInfo
	{
		float anchor[3];  // foot of the tree's axis, local space
		float rnd;        // 0..1, its own wind phase
		float scale;      // sway scale from its height
		float pad[3];
	};
	static_assert(sizeof(TreeInfo) == 32);

	struct Result
	{
		std::vector<std::vector<Mover>> movers;  // one list per input shape
		std::vector<TreeInfo>           treeInfo;  // shared by all shapes
		std::uint32_t                   components = 0;
		std::uint32_t                   cards = 0;
		std::uint32_t                   trees = 0;            // billboard trees
		std::uint32_t                   singleCardTrees = 0;
		std::uint32_t                   parts = 0;            // cards in the accepted billboard trees
		std::uint32_t                   fieldParts = 0;       // tree-only shapes: 3D pieces that sway
		std::uint32_t                   trunks = 0;           // tree-only shapes: 3D trees found by their trunk
		std::uint32_t                   attachedCrowns = 0;   // billboard crowns riding on a 3D trunk
		std::uint32_t                   looseCrowns = 0;      // 3D crowns with no trunk in reach (pinned at their base)

		const TreeInfo& Tree(const Mover& a_m) const { return treeInfo[a_m.tree]; }

		std::size_t MoverCount() const
		{
			std::size_t n = 0;
			for (const auto& m : movers) {
				n += m.size();
			}
			return n;
		}
	};

	Result Run(const Input& a_in);

	// Near trees: the vertices of one height slice of one shape, boxed.
	struct ZBox
	{
		float z0, z1, x0, x1, y0, y1;
	};

	// A shape cut into 64 slices along its own z (xyz triples in). Each box reaches up to the next
	// one and takes in its width: the surface runs on between them, so a low-poly trunk's sparse
	// rings leave no gaps and a lone vertex at a tip is as wide as what it leads into.
	std::vector<ZBox> Slices(const float* a_xyz, std::size_t a_count);

	// Does it stand like a tree? Somewhere in its lowest 30% a tree is only a trunk: narrower than
	// 55% of its full width and than half its height. Rocks, cliffs and tents are wide all the way
	// down. Checked on 618 standing trees (all pass, oaks and gnarled Reach trees too) and 134
	// rocks (91% fail).
	bool StandsLikeTree(const ZBox* a_boxes, std::size_t a_count);

	// The near-tree bend curve (0 below a_stiffness of the height, then rising to 1 at the top with
	// a_exponent) as the straight line a*u + b over the height u (0 foot .. 1 top), fitted closest
	// where the crown is. A transform can only move vertices along a line, and motion vectors come
	// from transforms.
	void BendLine(float a_stiffness, float a_exponent, float& a_a, float& a_b);

	float HalfToFloat(std::uint16_t a_h);
}
