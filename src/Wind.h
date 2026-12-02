#pragma once

namespace Wind
{
	// Values the compute shader needs, refreshed once per frame on the main thread.
	struct State
	{
		float phase = 0.0f;
		float wind = 0.0f;      // 0..1 from the weather
		float angle = 0.0f;     // radians
		float gustStrength = 1.0f;
		float gustRarity = 40.0f;
		float storminess = 0.0f;
	};

	void         Update(float a_dt, bool a_paused);
	const State& Get();
	const State& GetPrevious();  // last frame's values, for motion vectors

	// CPU copies of the shader's wind field (Shader::kWind), for trees leaned on the CPU.
	void  Offset(float a_x, float a_y, float a_phase, const State& a_s, float a_amplitude, float& a_ox, float& a_oy);
	float Gust(float a_x, float a_y, const State& a_s, float a_rnd);

	std::uint32_t UpdateCount();  // Update() calls so far, for the exported bridge
}
