#include "PCH.h"

#include "Settings.h"

namespace Settings
{
	namespace
	{
		Values g_values;

		std::wstring Path()
		{
			// Relative paths make the profile API fall back to C:\Windows, so build an absolute one.
			// The game's working directory is its install folder; MO2's VFS maps Data\ onto the mod.
			return (std::filesystem::current_path() / L"Data" / L"SKSE" / L"Plugins" / L"NelzicTreeSway.ini").wstring();
		}

		std::wstring W(const char* s) { return std::wstring(s, s + std::strlen(s)); }

		void Read(const std::wstring& a_path, const char* a_sec, const char* a_key, float& a_v)
		{
			wchar_t buf[64]{};
			GetPrivateProfileStringW(W(a_sec).c_str(), W(a_key).c_str(), L"", buf, 64, a_path.c_str());
			if (buf[0]) {
				try {
					if (const float v = std::stof(buf); std::isfinite(v)) {  // "nan" or "inf" would poison every sway
						a_v = v;
					}
				} catch (...) {
				}
			}
		}
		void Read(const std::wstring& a_path, const char* a_sec, const char* a_key, int& a_v)
		{
			a_v = static_cast<int>(GetPrivateProfileIntW(W(a_sec).c_str(), W(a_key).c_str(), a_v, a_path.c_str()));
		}
		void Read(const std::wstring& a_path, const char* a_sec, const char* a_key, bool& a_v)
		{
			int i = a_v ? 1 : 0;
			Read(a_path, a_sec, a_key, i);
			a_v = i != 0;
		}

		void Write(const std::wstring& a_path, const char* a_sec, const char* a_key, float a_v)
		{
			WritePrivateProfileStringW(W(a_sec).c_str(), W(a_key).c_str(), std::format(L"{:g}", a_v).c_str(), a_path.c_str());
		}
		void Write(const std::wstring& a_path, const char* a_sec, const char* a_key, int a_v)
		{
			WritePrivateProfileStringW(W(a_sec).c_str(), W(a_key).c_str(), std::to_wstring(a_v).c_str(), a_path.c_str());
		}
		void Write(const std::wstring& a_path, const char* a_sec, const char* a_key, bool a_v)
		{
			Write(a_path, a_sec, a_key, a_v ? 1 : 0);
		}
		void Read(const std::wstring& a_path, const char* a_sec, const char* a_key, std::string& a_v)
		{
			wchar_t buf[1024]{};
			GetPrivateProfileStringW(W(a_sec).c_str(), W(a_key).c_str(), W(a_v.c_str()).c_str(), buf, 1024, a_path.c_str());
			std::string out;
			for (const wchar_t* c = buf; *c; ++c) {
				out.push_back(static_cast<char>(*c < 128 ? *c : '?'));
			}
			a_v = out;
		}
		void Write(const std::wstring& a_path, const char* a_sec, const char* a_key, const std::string& a_v)
		{
			WritePrivateProfileStringW(W(a_sec).c_str(), W(a_key).c_str(), W(a_v.c_str()).c_str(), a_path.c_str());
		}

		// One table drives both load and save.
		template <class F>
		void Visit(F&& f)
		{
			auto& v = g_values;
			f("General", "bEnabled", v.enabled);
			f("General", "bDebugTint", v.debugTint);
			f("General", "bYieldToWindswept", v.yieldToWindswept);
			f("General", "iMaxNewShapesPerFrame", v.maxNewShapesPerFrame);
			f("General", "iLogCandidates", v.logCandidates);
			f("General", "bLogPerformance", v.logPerformance);

			f("Wind", "fAmplitude", v.amplitude);
			f("Wind", "fBaseSpeed", v.baseSpeed);
			f("Wind", "fWindSpeedGain", v.windSpeedGain);
			f("Wind", "fBendExponent", v.bendExponent);
			f("Wind", "fTreeSpread", v.treeSpread);
			f("Wind", "fFlutter", v.flutter);
			f("Wind", "fFlutterShare", v.flutterShare);
			f("Wind", "fFlutterSpeed", v.flutterSpeed);
			f("Wind", "fMinDistance", v.minDistance);
			f("Wind", "fNearScale", v.nearScale);
			f("Wind", "fNearRampEnd", v.nearRampEnd);
			f("Wind", "fLodMaxDistance", v.lodMaxDistance);
			f("Wind", "fLodFullRateDistance", v.lodFullRateDistance);
			f("Wind", "fBillboardSway", v.billboardSway);
			f("Wind", "fBillboardShake", v.billboardShake);
			f("Wind", "fCanopySway", v.canopySway);
			f("Wind", "fCanopyWobble", v.canopyWobble);

			f("Gusts", "fGustStrengthCalm", v.gustStrengthCalm);
			f("Gusts", "fGustRarityCalm", v.gustRarityCalm);
			f("Gusts", "fGustStrengthStorm", v.gustStrengthStorm);
			f("Gusts", "fGustRarityStorm", v.gustRarityStorm);
			f("Gusts", "fGustWindCalm", v.gustWindCalm);
			f("Gusts", "fGustWindStorm", v.gustWindStorm);
			f("Gusts", "fGustRainy", v.gustRainy);
			f("Gusts", "fGustSnow", v.gustSnow);
			f("Gusts", "fGustCloudy", v.gustCloudy);

			f("Detection", "fMinTreeHeight", v.minTreeHeight);
			f("Detection", "fMaxTreeHeight", v.maxTreeHeight);
			f("Detection", "iMaxCardVertices", v.maxCardVertices);
			f("Detection", "bAcceptSingleCards", v.acceptSingleCards);
			f("Detection", "fSingleCardMinAspect", v.singleCardMinAspect);
			f("Detection", "fReferenceTreeHeight", v.referenceTreeHeight);
			f("Detection", "fMaxTreeWidth", v.maxTreeWidth);
			f("Detection", "bPassthruShapesOnly", v.lodPassthruOnly);

			f("NearTrees", "bEnabled", v.nearEnabled);
			f("NearTrees", "iBendTrees", v.bendTrees);
			f("NearTrees", "fBendRange", v.bendRange);
			f("NearTrees", "bTiltOthers", v.tiltOthers);
			f("NearTrees", "fTiltRange", v.tiltRange);
			f("NearTrees", "fAmplitude", v.nearAmplitude);
			f("NearTrees", "fBendExponent", v.nearBendExponent);
			f("NearTrees", "fTrunkStiffness", v.trunkStiffness);
			f("NearTrees", "fCrownFlex", v.crownFlex);
			f("NearTrees", "fCrownFlexSpeed", v.crownFlexSpeed);
			f("NearTrees", "fNearLeanScale", v.nearLeanScale);
			f("NearTrees", "fReferenceTreeHeight", v.nearReferenceHeight);
			f("NearTrees", "bStaticsInTreesFolder", v.staticsInTreesFolder);
			f("NearTrees", "bSkinnedTrees", v.skinnedTrees);
			f("NearTrees", "sExcludeWords", v.excludeWords);
		}
	}

	Values& Get() { return g_values; }

	void Load()
	{
		const auto path = Path();
		Visit([&](const char* s, const char* k, auto& v) { Read(path, s, k, v); });
		auto& v = g_values;
		v.maxNewShapesPerFrame = std::clamp(v.maxNewShapesPerFrame, 1, 64);
		v.maxCardVertices = std::clamp(v.maxCardVertices, 4, 256);
		v.logCandidates = std::max(v.logCandidates, 0);
		v.bendTrees = std::clamp(v.bendTrees, 0, 512);
		v.nearBendExponent = std::clamp(v.nearBendExponent, 1.0f, 4.0f);  // below 1 the bend would kink where it starts
		v.trunkStiffness = std::clamp(v.trunkStiffness, 0.0f, 0.9f);
		v.crownFlex = std::clamp(v.crownFlex, 0.0f, 1.0f);
		v.crownFlexSpeed = std::clamp(v.crownFlexSpeed, 0.1f, 8.0f);
		v.nearLeanScale = std::clamp(v.nearLeanScale, 0.0f, 1.0f);
		v.lodFullRateDistance = std::max(v.lodFullRateDistance, 0.0f);
		for (float* k : { &v.billboardSway, &v.billboardShake, &v.canopySway, &v.canopyWobble }) {
			*k = std::clamp(*k, 0.0f, 4.0f);
		}
		// u8string, not string(): string() throws on paths outside the ANSI code page
		spdlog::info("settings: {} enabled={} amplitude={} baseSpeed={} gain={} debugTint={}",
			reinterpret_cast<const char*>(std::filesystem::path(path).u8string().c_str()), v.enabled, v.amplitude, v.baseSpeed, v.windSpeedGain, v.debugTint);
	}

	void Save()
	{
		const auto path = Path();
		Visit([&](const char* s, const char* k, auto& v) { Write(path, s, k, v); });
	}
}
