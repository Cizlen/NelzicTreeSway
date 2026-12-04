#include "PCH.h"

#include "Menu.h"

#include "Settings.h"
#include "Sway.h"

// SKSEMenuFramework.h (from the SKSE Menu Framework repo, resources/) expects these and the RE headers.
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <filesystem>
#include <format>
#include <functional>
#include <numbers>
#include <string>

#include "SKSEMenuFramework.h"

namespace Menu
{
	namespace
	{
		bool g_needsRebuild = false;

		void __stdcall Render()
		{
			using namespace ImGuiMCP;
			auto&      s = Settings::Get();
			const auto st = Sway::GetStats();

			Text("Nelzic Tree Sway");
			TextWrapped("Wind sway for every tree: loaded trees of any mesh, and distant DynDOLOD tree LOD (billboards, 3D and hybrid). No Community Shaders needed.");
			Separator();

			Checkbox("Enabled", &s.enabled);
			if (st.active) {
				Text("Distant: %u trees (%u 3D) in %u LOD shapes (%u still being read)", st.lodTrees, st.lodTrunks, st.lodShapes, st.lodPending);
				Text("Nearby: %u trees bending, %u shapes leaning, %u tree meshes known", st.bentTrees, st.leanedShapes, st.treeMeshes);
				Text("Cost: %u dispatches/frame (%u skipped, unchanged; %u caught up on sight), %.1f MB extra GPU memory", st.dispatches, st.skipped,
					st.catchUps, static_cast<double>(st.gpuBytes) / (1024.0 * 1024.0));
				Text("CPU on the main thread: %.2f ms per frame, worst %.2f ms (last second)", static_cast<double>(st.cpuAvgMs),
					static_cast<double>(st.cpuMaxMs));
			} else {
				Text("Status: idle (%s)", st.idleReason);
			}
			if (st.windsweptLoaded) {
				TextWrapped("Windswept (the Community Shaders version) is loaded as well.");
				Checkbox("Stay off while Windswept is loaded", &s.yieldToWindswept);
			}

			if (CollapsingHeader("Wind")) {
				SliderFloat("Base speed", &s.baseSpeed, 0.0f, 3.0f, "%.2f", 0);
				SliderFloat("Extra speed in strong wind", &s.windSpeedGain, 0.0f, 5.0f, "%.2f", 0);
				SliderFloat("Tree-to-tree variation", &s.treeSpread, 0.0f, 10.0f, "%.2f", 0);
				Separator();
				SliderFloat("Gust strength, calm", &s.gustStrengthCalm, 0.0f, 10.0f, "%.2f", 0);
				SliderFloat("Gust rarity, calm", &s.gustRarityCalm, 1.0f, 100.0f, "%.1f", 0);
				SliderFloat("Gust strength, storm", &s.gustStrengthStorm, 0.0f, 10.0f, "%.2f", 0);
				SliderFloat("Gust rarity, storm", &s.gustRarityStorm, 1.0f, 100.0f, "%.1f", 0);
				SliderFloat("Wind counted as calm", &s.gustWindCalm, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Wind counted as storm", &s.gustWindStorm, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Storminess in rain", &s.gustRainy, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Storminess in snow", &s.gustSnow, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Storminess when cloudy", &s.gustCloudy, 0.0f, 1.0f, "%.2f", 0);
			}

			if (CollapsingHeader("Nearby trees")) {
				Checkbox("Sway loaded trees", &s.nearEnabled);
				SliderFloat("Sway at the top (units, normal-height tree)", &s.nearAmplitude, 0.0f, 150.0f, "%.0f", 0);
				SliderFloat("Normal tree height (units)", &s.nearReferenceHeight, 200.0f, 5000.0f, "%.0f", 0);
				SliderFloat("Still part of the trunk (share of height)", &s.trunkStiffness, 0.0f, 0.9f, "%.2f", 0);
				SliderFloat("Bend curve above it (higher = only the very top)", &s.nearBendExponent, 1.0f, 4.0f, "%.2f", 0);
				SliderFloat("Crown flex (branches swing on their own)", &s.crownFlex, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Crown flex speed", &s.crownFlexSpeed, 0.1f, 8.0f, "%.2f", 0);
				SliderFloat("Lean of close trees without their own bend", &s.nearLeanScale, 0.0f, 1.0f, "%.2f", 0);
				SliderInt("Trees that truly bend (nearest)", &s.bendTrees, 0, 256, "%d", 0);
				SliderFloat("Bend only within (units)", &s.bendRange, 500.0f, 20000.0f, "%.0f", 0);
				Checkbox("Every other loaded tree leans from its base", &s.tiltOthers);
				SliderFloat("Lean within (units)", &s.tiltRange, 2000.0f, 80000.0f, "%.0f", 0);
				TextWrapped("The nearest trees bend: the lower trunk stays still, the bend grows towards the top, and the outer branches swing a little on their own. Each has its own GPU copy, about 1 MB. Trees further away lean as a whole, which costs nothing and looks the same at a distance; close trees still waiting for a bend lean less. The game's own leaf flutter keeps running on top.");
				g_needsRebuild |= Checkbox("Count statics in a trees folder as trees", &s.staticsInTreesFolder);
				g_needsRebuild |= Checkbox("Include skinned tree meshes", &s.skinnedTrees);
			}

			if (CollapsingHeader("Distant trees (LOD)")) {
				SliderFloat("Sway amount", &s.amplitude, 0.0f, 300.0f, "%.0f", 0);
				SliderFloat("Bend curve", &s.bendExponent, 0.3f, 4.0f, "%.2f", 0);
				SliderFloat("Leaf flutter", &s.flutter, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Share of trees that flutter", &s.flutterShare, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Flutter speed", &s.flutterSpeed, 0.0f, 20.0f, "%.2f", 0);
				SliderFloat("Billboard sway", &s.billboardSway, 0.0f, 2.0f, "%.2f", 0);
				SliderFloat("Billboard shake", &s.billboardShake, 0.0f, 2.0f, "%.2f", 0);
				SliderFloat("3D canopy sway", &s.canopySway, 0.0f, 2.0f, "%.2f", 0);
				SliderFloat("3D canopy wobble", &s.canopyWobble, 0.0f, 2.0f, "%.2f", 0);
				TextWrapped("Billboards are flat tree pictures, 3D canopies the crowns of 3D tree LOD. Sway scales the slow lean in the wind, shake / wobble the fast flutter on top (Leaf flutter x this). Too much billboard shake makes the painted trunk jitter.");
				SliderFloat("Gentle band starts at (units)", &s.minDistance, 0.0f, 60000.0f, "%.0f", 0);
				SliderFloat("Gentle band strength", &s.nearScale, 0.0f, 1.0f, "%.2f", 0);
				SliderFloat("Full sway from (units)", &s.nearRampEnd, 0.0f, 120000.0f, "%.0f", 0);
				SliderFloat("Stop swaying beyond (units)", &s.lodMaxDistance, 20000.0f, 400000.0f, "%.0f", 0);
				SliderFloat("Update every frame within (units, 0 = always)", &s.lodFullRateDistance, 0.0f, 100000.0f, "%.0f", 0);
				TextWrapped("Further LOD is updated every 2nd frame, and beyond twice that distance every 3rd. Its sway is a fraction of a pixel per frame there, so this saves GPU work you can't see.");
				Separator();
				TextWrapped("How trees are recognised in the LOD meshes (applies after Rebuild):");
				g_needsRebuild |= Checkbox("Only DynDOLOD tree/object passthru shapes", &s.lodPassthruOnly);
				g_needsRebuild |= SliderFloat("Smallest tree (units)", &s.minTreeHeight, 0.0f, 2000.0f, "%.0f", 0);
				g_needsRebuild |= SliderFloat("Tallest tree (units)", &s.maxTreeHeight, 1000.0f, 30000.0f, "%.0f", 0);
				g_needsRebuild |= SliderInt("Most vertices in one card", &s.maxCardVertices, 4, 64, "%d", 0);
				g_needsRebuild |= Checkbox("Accept lone (uncrossed) cards", &s.acceptSingleCards);
				g_needsRebuild |= SliderFloat("Lone card: height / width at least", &s.singleCardMinAspect, 0.0f, 3.0f, "%.2f", 0);
				g_needsRebuild |= SliderFloat("Tree height for normal sway", &s.referenceTreeHeight, 200.0f, 5000.0f, "%.0f", 0);
			}

			if (CollapsingHeader("Debug")) {
				g_needsRebuild |= Checkbox("Paint swaying trees red", &s.debugTint);
				TextWrapped("Bent trees turn red where their mesh has vertex colours (leaves, usually). Distant billboards turn red after Rebuild. Leaning trees aren't painted.");
				if (Button("Rebuild")) {
					Sway::RequestRebuild();
					g_needsRebuild = false;
				}
				if (g_needsRebuild) {
					SameLine(0.0f, -1.0f);
					Text("(changes pending)");
				}
				Separator();
				if (Sway::DrawCountRunning()) {
					Text("Counting draws... (starts when the game runs, takes 5 seconds)");
				} else if (Button("Count draws for 5 seconds")) {
					Sway::RequestDrawCount(300);
				}
				TextWrapped("Sorts every draw by render pass (colour, depth, each shadow cascade) and by what it draws. Close the menu and stand still while it counts. The result is written to the log and shown here.");
				for (const auto& line : Sway::GetDrawCount()) {
					TextWrapped("%s", line.c_str());
				}
			}
		}

		void __stdcall OnMenuEvent(SKSEMenuFramework::Model::EventType a_type)
		{
			if (a_type == SKSEMenuFramework::Model::kCloseMenu) {
				Settings::Save();
				if (g_needsRebuild) {
					Sway::RequestRebuild();
					g_needsRebuild = false;
				}
			}
		}
	}

	void Register()
	{
		// Not SKSEMenuFramework::IsInstalled(): that checks a relative path, which breaks under some mod managers.
		if (!GetMenuFrameworkModule()) {
			spdlog::warn("SKSE Menu Framework is not loaded; settings are INI-only");
			return;
		}
		SKSEMenuFramework::SetSection("Nelzic Tree Sway");
		SKSEMenuFramework::AddSectionItem("Settings", Render);
		SKSEMenuFramework::AddEvent(OnMenuEvent, 0.0f);
		spdlog::info("settings page added to SKSE Menu Framework");
	}
}
