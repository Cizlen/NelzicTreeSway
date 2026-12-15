#include "PCH.h"

#include "Menu.h"
#include "Settings.h"
#include "Sway.h"

namespace
{
	void InitLog()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) {
			return;
		}
		std::shared_ptr<spdlog::sinks::basic_file_sink_mt> sink;
		try {
			// path::string() throws when the Documents path has characters outside the ANSI code page;
			// then run without a log rather than fail the game's start.
			sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "NelzicTreeSway.log").string(), true);
		} catch (...) {
			return;
		}
		auto logger = std::make_shared<spdlog::logger>("NelzicTreeSway", std::move(sink));
		logger->set_pattern("[%H:%M:%S.%e] [%t] [%l] %v");
		logger->set_level(spdlog::level::info);
		logger->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(logger));
	}

	// Main::Update: one call per frame on the main (render) thread.
	struct MainUpdate
	{
		static void thunk()
		{
			func();
			using clock = std::chrono::steady_clock;
			static auto last = clock::now();
			const auto  now = clock::now();
			const float dt = std::chrono::duration<float>(now - last).count();
			last = now;
			try {
				Sway::OnFrame(dt);
			} catch (...) {
				spdlog::error("an error in the frame update was caught; sway skips this frame");  // never unwind into the game
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	bool InstallMainUpdate()
	{
		// VR: 0x7EE, as Open Animation Replacer and others use (0x748 sits inside another call there).
		REL::Relocation<std::uintptr_t> target{ RELOCATION_ID(35565, 36564),
			REL::Relocate(std::ptrdiff_t{ 0x748 }, std::ptrdiff_t{ 0xC26 }, std::ptrdiff_t{ 0x7EE }) };
		if (*reinterpret_cast<const std::uint8_t*>(target.address()) != 0xE8) {
			spdlog::critical("Main::Update hook site is not a call; this game version is unsupported, plugin stays off");
			return false;
		}
		MainUpdate::func = SKSE::GetTrampoline().write_call<5>(target.address(), MainUpdate::thunk);
		return true;
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg->type == SKSE::MessagingInterface::kPostLoad) {
			Sway::OnPostLoad();
			Menu::Register();
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse, { .log = false });
	SKSE::AllocTrampoline(64);
	InitLog();

	const auto ver = a_skse->RuntimeVersion();
	spdlog::info("Nelzic Tree Sway {} on Skyrim {}", SKSE::PluginDeclaration::GetSingleton()->GetVersion().string(), ver.string());

	Settings::Load();
	if (!InstallMainUpdate()) {
		return true;
	}
	Sway::Install();

	if (!SKSE::GetMessagingInterface()->RegisterListener(OnMessage)) {
		spdlog::error("could not register the SKSE message listener");
	}
	return true;
}
