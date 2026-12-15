#pragma once

namespace Settings
{
	struct Values
	{
		// [General]
		bool enabled = true;
		bool debugTint = false;            // paint detected billboard trees red (rebuilds the cache)
		bool yieldToWindswept = true;      // stay off if the CS version of Windswept is loaded
		int  maxNewShapesPerFrame = 4;     // how many unseen LOD shapes are picked up per frame
		int  logCandidates = 25;           // describe this many LOD shapes in the log
		bool logPerformance = false;       // write the plugin's cost to the log every ~10 s (for VR, which has no SKSE Menu Framework)

		// [Wind] - defaults are Windswept's
		float amplitude = 80.0f;
		float baseSpeed = 0.6f;
		float windSpeedGain = 1.4f;
		float bendExponent = 1.5f;
		float treeSpread = 2.5f;
		float flutter = 0.25f;
		float flutterShare = 0.6f;
		float flutterSpeed = 7.0f;
		float minDistance = 10000.0f;
		float nearScale = 0.6f;
		float nearRampEnd = 40000.0f;
		float lodMaxDistance = 100000.0f;  // LOD shapes further than this stay still (sway would be sub-pixel)
		float lodFullRateDistance = 20000.0f;  // LOD shapes further than this are refreshed every 2nd frame, twice as far every 3rd (0 = always every frame)
		// LOD trees come in two kinds that used to share one motion: billboard cards (flat tree pictures) and the
		// crown pieces of 3D tree LOD. Sway = the slow wind lean, shake / wobble = the fast flutter on top.
		float billboardSway = 1.0f;
		float billboardShake = 0.35f;      // was 1: the cards' corners jittered so much the painted trunk shook
		float canopySway = 1.0f;
		float canopyWobble = 0.35f;        // 3D crowns had no flutter at all, so they never matched the billboards

		// [Gusts]
		float gustStrengthCalm = 1.0f;
		float gustRarityCalm = 40.0f;
		float gustStrengthStorm = 4.0f;
		float gustRarityStorm = 4.0f;
		float gustWindCalm = 0.15f;
		float gustWindStorm = 0.6f;
		float gustRainy = 1.0f;
		float gustSnow = 0.85f;
		float gustCloudy = 0.35f;

		// [Detection] - changes need a rebuild
		float minTreeHeight = 250.0f;
		float maxTreeHeight = 12000.0f;
		int   maxCardVertices = 24;
		bool  acceptSingleCards = true;
		float singleCardMinAspect = 0.6f;
		float referenceTreeHeight = 1500.0f;
		float maxTreeWidth = 3500.0f;      // LOD pieces never group into anything wider (keeps forests apart)
		bool  lodPassthruOnly = true;      // only DynDOLOD "...passthru" shapes (not grass); off = every LOD shape

		// [NearTrees] - loaded trees, any mesh
		bool  nearEnabled = true;
		int   bendTrees = 48;              // nearest trees that get a real bend (own vertex copy each)
		float bendRange = 6000.0f;         // only trees this close are bent
		bool  tiltOthers = true;           // every other loaded tree leans from its base (no extra memory)
		float tiltRange = 40000.0f;
		float nearAmplitude = 30.0f;       // top of a reference-height tree, world units
		float nearBendExponent = 2.0f;     // curve of the bend above the still part of the trunk
		float trunkStiffness = 0.3f;       // share of the tree's height (from its foot) that doesn't move
		float crownFlex = 0.2f;            // outer branches swing on their own, as a share of the top sway
		float crownFlexSpeed = 2.3f;       // ... this many times faster than the trunk sway
		float nearLeanScale = 0.35f;       // how much close trees without their own bend lean (1 = as far trees)
		float nearReferenceHeight = 1500.0f;
		bool  staticsInTreesFolder = true; // STAT forms whose model is under ...\trees\ count as trees
		bool  skinnedTrees = true;
		std::string excludeWords = "stump,log,root,debris,driftwood,fallen,deadwood,hollow";
	};

	Values& Get();
	void    Load();
	void    Save();
}
