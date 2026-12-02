#pragma once

namespace Sway
{
	struct Stats
	{
		// distant billboard trees (object LOD)
		std::uint32_t lodShapes = 0;     // LOD shapes that hold swaying trees
		std::uint32_t lodTrees = 0;      // all trees found in them
		std::uint32_t lodTrunks = 0;     // ... of which 3D trees found by their trunk
		std::uint32_t lodPending = 0;    // being read or analysed
		// loaded trees
		std::uint32_t treeMeshes = 0;    // distinct tree meshes seen
		std::uint32_t bentTrees = 0;     // trees with their own bending copy
		std::uint32_t leanedShapes = 0;  // tree shapes leaned from the base last frame
		// cost
		std::uint32_t dispatches = 0;    // compute dispatches last frame
		std::uint32_t skipped = 0;       // ... and ones skipped because nothing changed
		std::uint32_t catchUps = 0;      // copies refreshed right before their draw (just came into view)
		float         cpuAvgMs = 0.0f;   // the plugin's main-thread time per frame (measured while the menu is open)
		float         cpuMaxMs = 0.0f;   // ... worst frame of the last second
		std::uint64_t gpuBytes = 0;      // extra GPU memory held
		std::uint32_t tracked = 0;       // meshes looked at and still cached
		bool          active = false;
		bool          gpuFailed = false;
		bool          windsweptLoaded = false;
		const char*   idleReason = "";
	};

	void  Install();                 // vtable hooks, call from SKSEPluginLoad
	void  OnPostLoad();              // conflict checks
	void  OnFrame(float a_dt);       // main thread, once per frame
	void  RequestRebuild();          // drop everything and analyse again
	Stats GetStats();

	// Debug: count every draw by render pass and kind for a_frames frames once the game runs; the
	// result goes to the log and to GetDrawCount().
	void                     RequestDrawCount(int a_frames);
	bool                     DrawCountRunning();
	std::vector<std::string> GetDrawCount();
}
