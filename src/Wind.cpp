#include "PCH.h"

#include "Wind.h"

#include "Settings.h"

namespace Wind
{
	namespace
	{
		State  g_state;
		State  g_prev;
		double g_phase = 0.0;
		bool   g_seeded = false;
		std::uint32_t g_updates = 0;  // read by the exported bridge below

		// Every frequency in the sway maths (1.1, 2.7, 1.9, 0.23, flutter 7) is a multiple of 0.01,
		// so the whole pattern repeats after 200*pi. Wrapping there keeps sin() precise forever.
		constexpr double kPhaseWrap = 200.0 * std::numbers::pi;

		struct Sample
		{
			float wind = 0.0f;
			float angle = 0.0f;
			float klass = 0.0f;  // weather-type gust floor
		};

		Sample FromWeather(const RE::TESWeather* a_w)
		{
			Sample s;
			if (!a_w) {
				return s;
			}
			const auto& d = a_w->data;
			s.wind = static_cast<float>(d.windSpeed) / 255.0f;
			s.angle = static_cast<float>(static_cast<std::uint8_t>(d.windDirection)) / 256.0f * 2.0f * std::numbers::pi_v<float>;
			const auto& cfg = Settings::Get();
			const auto  f = d.flags;
			if (f.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
				s.klass = cfg.gustRainy;
			} else if (f.any(RE::TESWeather::WeatherDataFlag::kSnow)) {
				s.klass = cfg.gustSnow;
			} else if (f.any(RE::TESWeather::WeatherDataFlag::kCloudy)) {
				s.klass = cfg.gustCloudy;
			}
			return s;
		}

		float LerpAngle(float a, float b, float t)
		{
			constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
			float           d = std::fmod(b - a, kTwoPi);
			if (d > std::numbers::pi_v<float>) {
				d -= kTwoPi;
			} else if (d < -std::numbers::pi_v<float>) {
				d += kTwoPi;
			}
			return a + d * t;
		}

		float Smoothstep(float e0, float e1, float x)
		{
			const float t = std::clamp((x - e0) / std::max(e1 - e0, 1e-4f), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}
	}

	const State& Get() { return g_state; }
	const State& GetPrevious() { return g_prev; }

	void Offset(float a_x, float a_y, float a_phase, const State& a_s, float a_amplitude, float& a_ox, float& a_oy)
	{
		const float p = (a_x * 0.00047f + a_y * 0.00061f) + (a_x * 0.0013f - a_y * 0.0011f);
		const float gust = std::sin(a_phase * 1.10f + p) + 0.35f * std::sin(a_phase * 2.70f + p * 1.7f);
		const float side = 0.30f * std::sin(a_phase * 1.90f + p * 1.3f);
		const float dx = std::sin(a_s.angle), dy = std::cos(a_s.angle);
		const float px = -dy, py = dx;
		const float strength = a_amplitude * (0.35f + 0.65f * std::clamp(a_s.wind, 0.0f, 1.0f));
		a_ox = (dx * (0.5f + 0.5f * gust) + px * side) * strength;
		a_oy = (dy * (0.5f + 0.5f * gust) + py * side) * strength;
	}

	float Gust(float a_x, float a_y, const State& a_s, float a_rnd)
	{
		const float v = std::clamp(std::sin(a_s.phase * 0.23f + a_rnd * 37.0f + a_x * 0.00031f + a_y * 0.00027f), 0.0f, 1.0f);
		return 1.0f + a_s.gustStrength * std::pow(v, std::max(a_s.gustRarity, 1.0f));
	}

	void Update(float a_dt, bool a_paused)
	{
		const auto& cfg = Settings::Get();
		g_prev = g_state;
		++g_updates;

		// target values from the current weather, blended with the outgoing one during a transition
		Sample target;
		if (auto* sky = RE::Sky::GetSingleton(); sky && sky->currentWeather) {
			const Sample cur = FromWeather(sky->currentWeather);
			if (sky->lastWeather && sky->lastWeather != sky->currentWeather) {
				const Sample last = FromWeather(sky->lastWeather);
				const float  t = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
				target.wind = std::lerp(last.wind, cur.wind, t);
				target.angle = LerpAngle(last.angle, cur.angle, t);
				target.klass = std::lerp(last.klass, cur.klass, t);
			} else {
				target = cur;
			}
		}

		// Smooth over a couple of seconds so a weather change never makes the forest jump.
		const float k = g_seeded ? 1.0f - std::exp(-std::max(a_dt, 0.0f) / 2.0f) : 1.0f;
		g_seeded = true;
		g_state.wind = std::lerp(g_state.wind, target.wind, k);
		g_state.angle = LerpAngle(g_state.angle, target.angle, k);

		const float storm = std::max(Smoothstep(cfg.gustWindCalm, cfg.gustWindStorm, g_state.wind), target.klass);
		g_state.storminess = std::lerp(g_state.storminess, storm, k);
		g_state.gustStrength = std::lerp(cfg.gustStrengthCalm, cfg.gustStrengthStorm, g_state.storminess);
		g_state.gustRarity = std::lerp(cfg.gustRarityCalm, cfg.gustRarityStorm, g_state.storminess);

		if (!a_paused) {
			const double speed = cfg.baseSpeed + cfg.windSpeedGain * g_state.wind;
			g_phase = std::fmod(g_phase + std::clamp(a_dt, 0.0f, 0.1f) * speed, kPhaseWrap);
		}
		g_state.phase = static_cast<float>(g_phase);
	}

	std::uint32_t UpdateCount() { return g_updates; }
}

// Read-only bridge for other plugins (Weather Effects Extended): the wind field this frame, so
// their wind-driven effects gust in step with the trees. Writes up to a_count floats:
// phase, wind (0..1), angle (radians), gustStrength, gustRarity, storminess, update counter.
// Returns how many were written. Call it on the main thread.
extern "C" __declspec(dllexport) int NelzicTreeSway_GetWindState(float* a_out, int a_count)
{
	if (!a_out || a_count <= 0) {
		return 0;
	}
	const auto& s = Wind::Get();
	const float v[7] = { s.phase, s.wind, s.angle, s.gustStrength, s.gustRarity, s.storminess,
		static_cast<float>(Wind::UpdateCount() & 0xFFFFFF) };
	const int n = std::min(a_count, 7);
	for (int i = 0; i < n; ++i) {
		a_out[i] = v[i];
	}
	return n;
}
