#include "Hooks.h"
#include "VfuncHook.h"
#include "Occlusion.h"

#include "Config.h"
#include "GpuTimer.h"
#include "RenderLock.h"

#include "InstancingAnalysis.h"
#include "LightGather.h"
#include "LightShadowCache.h"
#include "ShadowCulling.h"
#include "Stats.h"
#include "TextureStream.h"
#include "WaitProbe.h"

namespace Hooks
{
	namespace
	{
		using VM = RE::BSScript::Internal::VirtualMachine;
		const std::thread::id g_mainThread = std::this_thread::get_id();  // Plugin-Start = Main-Thread

		// Alle ~600 Frames: wo wartet der Main-Thread in SkyrimSE.exe? (RVA -> naechstgelegene Address-Library-ID)
		void ReportEngineWaits()
		{
			static std::uint32_t frames = 0;
			// Nur mit den Entwickler-Messungen (sonst nichts gesammelt: leere Zeile alle 10 s, Offset2ID-Aufbau = Ruckler)
			if (!Config::engineProbes || ++frames % 600 != 0) {
				return;
			}
			std::array<WaitProbe::CallerStat, WaitProbe::kMaxCallers> callers{};
			const auto n = WaitProbe::TakeCallers(callers.data(), callers.size());
			if (!Config::analysis.load(std::memory_order_relaxed)) {
				std::array<WaitProbe::ChainStat, WaitProbe::kMaxChains> drop{};
				WaitProbe::TakeChains(false, drop.data(), drop.size());
				WaitProbe::TakeChains(true, drop.data(), drop.size());
				return;
			}
			std::sort(callers.begin(), callers.begin() + n, [](const auto& a, const auto& b) { return a.ns > b.ns; });

			static const REL::Offset2ID offset2id;
			logger::info("[Engine-Wait] Top wait sites (main thread, over 600 frames):");
			for (std::size_t i = 0; i < n && i < 10; ++i) {
				const auto& c = callers[i];
				auto it = std::upper_bound(offset2id.begin(), offset2id.end(), c.rva, [](std::uintptr_t a_off, const auto& a_map) { return a_off < a_map.offset; });
				std::uint64_t id = 0, delta = 0;
				if (it != offset2id.begin()) {
					--it;
					id = it->id;
					delta = c.rva - it->offset;
				}
				logger::info("[Engine-Wait]   RVA 0x{:X} (ID {} +0x{:X}): {:.2f} ms/frame, {:.1f} calls/frame",
					c.rva, id, delta, c.ns / 1e6 / 600.0, c.calls / 600.0);
			}

			// Aufrufketten: Wer ruft die Wartestellen auf? (ID +Versatz je Ebene, von innen nach aussen)
			const auto idOf = [&](std::uintptr_t a_rva) {
				if (!a_rva) {
					return std::string("-");
				}
				auto it = std::upper_bound(offset2id.begin(), offset2id.end(), a_rva, [](std::uintptr_t a_off, const auto& a_map) { return a_off < a_map.offset; });
				if (it == offset2id.begin()) {
					return std::format("0x{:X}", a_rva);
				}
				--it;
				return std::format("{}+0x{:X}", it->id, a_rva - it->offset);
			};
			for (const bool longWaits : { false, true }) {
				std::array<WaitProbe::ChainStat, WaitProbe::kMaxChains> chains{};
				const auto cn = WaitProbe::TakeChains(longWaits, chains.data(), chains.size());
				std::sort(chains.begin(), chains.begin() + cn, [](const auto& a, const auto& b) { return a.ns > b.ns; });
				logger::info("[Engine-Wait] {} (main thread, over 600 frames):", longWaits ? "long waits >= 0.5 ms by call chain" : "call chains (every 32nd wait, time extrapolated)");
				for (std::size_t i = 0; i < cn && i < 8; ++i) {
					const auto& c = chains[i];
					std::string chain;
					for (std::size_t d = 0; d < WaitProbe::kChainDepth; ++d) {
						chain += (d ? " < " : "") + idOf(c.rva[d]);
					}
					logger::info("[Engine-Wait]   {:.2f} ms/frame | {} {} | max {:.2f} ms | {}", c.ns / 1e6 / 600.0, c.calls, longWaits ? "waits" : "samples", c.maxNs / 1e6, chain);
				}
			}
		}

		template <class T>
		void WriteVfunc(REL::VariantID a_vtable, std::size_t a_index, const char* a_name)
		{
			REL::Relocation<std::uintptr_t> vtbl{ a_vtable };
			VfuncHook::Write(vtbl, a_index, T::thunk, T::func);
			logger::info("Hook installed: {} (vfunc 0x{:X})", a_name, a_index);
		}

		// IVirtualMachine::Update (04) - Papyrus-Skriptausfuehrung pro Frame
		struct VMUpdate
		{
			static void thunk(VM* a_this, float a_budget)
			{
				ZoneScopedN("Papyrus VM Update");
				Stats::ScopedTimer timer{ Stats::Zone::PapyrusUpdate };
				func(a_this, a_budget);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// IVirtualMachine::UpdateTasklets (05) - latente Native-Calls / Tasklets
		struct VMUpdateTasklets
		{
			static void thunk(VM* a_this, float a_budget)
			{
				ZoneScopedN("Papyrus Tasklets");
				Stats::ScopedTimer timer{ Stats::Zone::PapyrusTasklets };
				func(a_this, a_budget);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// IVirtualMachine::SetOverstressed (06) - VM meldet Skript-Ueberlast ("Stack-Dump"-Vorstufe)
		struct VMSetOverstressed
		{
			static void thunk(VM* a_this, bool a_set)
			{
				if (a_set) {
					Stats::OnOverstressed();
					TracyMessageLC("Papyrus VM overstressed", 0xFF4040);
				}
				func(a_this, a_set);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

#if !defined(SPS_TEXTURES_ONLY) && !defined(SPS_VR)
		// Die Papyrus-Hooks messen nur Zeiten fuer das Analyse-Protokoll. Ohne Analyse bleiben sie weg: andere Mods, die
		// IVirtualMachine::Update selbst hooken (Script Latency Fix NG), vertragen keinen zweiten Hook (Nexus 13.12.2026).
		// Erst beim Einschalten der Analyse setzen - aus PlayerUpdate, also auf dem Main-Thread, der die VM auch aktualisiert.
		void InstallVMHooksOnce()
		{
			static bool installed = false;
			if (installed) {
				return;
			}
			installed = true;
			const auto& vmVtbl = RE::VTABLE_BSScript__Internal__VirtualMachine[0];
			WriteVfunc<VMUpdate>(vmVtbl, 0x04, "VirtualMachine::Update");
			WriteVfunc<VMUpdateTasklets>(vmVtbl, 0x05, "VirtualMachine::UpdateTasklets");
			WriteVfunc<VMSetOverstressed>(vmVtbl, 0x06, "VirtualMachine::SetOverstressed");
		}
#endif

		// Actor::Update (AD) auf PlayerCharacter - einmal pro Spiel-Frame -> Frame-Grenze
		struct PlayerUpdate
		{
			static void thunk(RE::PlayerCharacter* a_this, float a_delta)
			{
				FrameMark;
				Stats::OnFrame();
#if defined(SPS_TEXTURES_ONLY)
				// Textur-Build: nur Einstellungen und Textur-Streaming je Frame
				Config::ReloadIfChanged();
				TextureStream::OnFrame();
#elif defined(SPS_VR)
				// VR-Build: Textur-Streaming + Schatten-Culling einzelner Meshes (ruft ReloadIfChanged und TextureStream::OnFrame)
				ShadowCulling::OnFrame();
#else
				if (Config::analysis.load(std::memory_order_relaxed)) {
					InstallVMHooksOnce();
				}
				ShadowCulling::OnFrame();
				InstancingAnalysis::OnFrame();
				ReportEngineWaits();
				if (const auto renderer = RE::BSGraphics::Renderer::GetSingleton()) {
					// Queries am Immediate Context ausserhalb der Engine-Draws - nur mit freier Render-Sperre (nie warten)
					if (const TryRenderLock renderLock; renderLock)
					GpuTimer::FrameBoundary(renderer->GetRuntimeData().forwarder, renderer->GetRuntimeData().context, Config::analysis.load(std::memory_order_relaxed));
				}
#endif
				ZoneScopedN("Player Update");
				Stats::ScopedTimer timer{ Stats::Zone::PlayerUpdate };
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Actor::Update (AD) auf Character - pro aktivem NPC
		struct CharacterUpdate
		{
			static void thunk(RE::Character* a_this, float a_delta)
			{
				ZoneScopedN("NPC Update");
				if (TracyIsConnected) {
					if (const auto name = a_this->GetDisplayFullName()) {
						ZoneText(name, std::strlen(name));
					}
				}
				Stats::CountNpcUpdate();
				Stats::ScopedTimer timer{ Stats::Zone::NpcUpdate };
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// IDXGISwapChain::Present (vfunc 8): wie lange die CPU bei der Bildausgabe wartet. Lang = GPU-begrenzt
		// (oder FPS-Limit/VSync), kurz = CPU-begrenzt. Nur Zeitmessung.
		struct Present
		{
			static long thunk(void* a_swapChain, std::uint32_t a_syncInterval, std::uint32_t a_flags)
			{
				// Zeitmessung und Erfassung nur fuer die Bildausgabe im Spiel (Main-Thread); Hauptmenue/Ladebildschirm praesentieren aus eigenem Thread
				static const std::thread::id mainThread = g_mainThread;
				if (std::this_thread::get_id() != mainThread) {
					// Hauptmenue / Ladebildschirm (eigener Thread): nur Einstellungen speichern, keine Zeitmessung/Erfassung
					Config::ReloadIfIdle();
					return func(a_swapChain, a_syncInterval, a_flags);
				}
#ifndef SPS_TEXTURES_ONLY
				LightShadowCache::OnPresent();
				Occlusion::OnPresent();
#endif
				Config::ReloadIfIdle();
				Stats::ScopedTimer timer{ Stats::Zone::PresentWait };
				return func(a_swapChain, a_syncInterval, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		class EventSink :
			public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>,
			public RE::BSTEventSink<RE::MenuOpenCloseEvent>,
			public RE::BSTEventSink<RE::TESActivateEvent>,
			public RE::BSTEventSink<RE::TESOpenCloseEvent>
		{
		public:
			static EventSink* GetSingleton()
			{
				static EventSink singleton;
				return &singleton;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override
			{
				Stats::OnCellLoaded();
				LightGather::Reset();
				if (TracyIsConnected && a_event && a_event->cell) {
					const auto msg = std::format("Cell geladen: {}", a_event->cell->GetFormEditorID());
					TracyMessageC(msg.data(), msg.size(), 0x40A0FF);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			// Tueren fuer "Verdeckte Objekte weglassen": beim Aktivieren beginnt die Drehung (ca. 1-2 s), Oeffnen/Schliessen
			// meldet ihr Ende
			static bool IsDoor(const RE::TESObjectREFR* a_ref) noexcept
			{
				const auto base = a_ref ? a_ref->GetBaseObject() : nullptr;
				return base && base->GetFormType() == RE::FormType::Door;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* a_event, RE::BSTEventSource<RE::TESActivateEvent>*) override
			{
				if (a_event && IsDoor(a_event->objectActivated.get())) {
					Occlusion::NoteDoorMoving(a_event->objectActivated.get(), 3.0f);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESOpenCloseEvent* a_event, RE::BSTEventSource<RE::TESOpenCloseEvent>*) override
			{
				if (a_event && IsDoor(a_event->ref.get())) {
					Occlusion::NoteDoorMoving(a_event->ref.get(), 0.5f);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				Stats::OnMenuEvent();
				// Vor dem Abbau der Welt/Zellen alle eigenen Verweise freigeben (Ladebildschirm oeffnet vor dem Entladen)
				if (a_event && a_event->opening && (a_event->menuName == RE::MainMenu::MENU_NAME || a_event->menuName == RE::LoadingMenu::MENU_NAME)) {
					TextureStream::Reset(a_event->menuName == RE::MainMenu::MENU_NAME ? "main menu" : "loading screen");
					LightShadowCache::Reset();
					LightGather::Reset();
					ShadowCulling::ResetWorld();
					Occlusion::Reset();
				}
				if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME) {
					// Ladezeit: vom Oeffnen bis zum Schliessen des Ladebildschirms, mit Texturen, die dabei geladen wurden
					static std::chrono::steady_clock::time_point opened{};
					static std::uint64_t                         loaded0 = 0, reduced0 = 0;
					if (a_event->opening) {
						opened = std::chrono::steady_clock::now();
						TextureStream::GetLoadCounters(loaded0, reduced0);
					} else {
						TextureStream::ReleaseHolds();
						if (opened.time_since_epoch().count() != 0) {
							std::uint64_t loaded = 0, reduced = 0;
							TextureStream::GetLoadCounters(loaded, reduced);
							logger::info("[Load] loading screen {:.1f} s | textures loaded {} (of these reduced {}) | texture streaming {} | SPS {}",
								std::chrono::duration<double>(std::chrono::steady_clock::now() - opened).count(), loaded - loaded0, reduced - reduced0,
								TextureStream::StreamingActive() ? "on" : "off", Config::masterEnabled.load(std::memory_order_relaxed) ? "on" : "off");
							opened = {};
						}
					}
				}
				if (TracyIsConnected && a_event) {
					const auto msg = std::format("Menue {}: {}", a_event->opening ? "auf" : "zu", a_event->menuName.c_str());
					TracyMessage(msg.data(), msg.size());
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
	}

	void Install()
	{
#if defined(SPS_TEXTURES_ONLY)
		// Textur-Build: nur der Frame-Takt (keine Papyrus-/NPC-Zeitmessung)
		WriteVfunc<PlayerUpdate>(RE::VTABLE_PlayerCharacter[0], 0xAD, "PlayerCharacter::Update");
#elif defined(SPS_VR)
		// Skyrim VR 1.4.15: Actor::Update liegt zwei vtable-Plaetze weiter (0xAF statt 0xAD) - offline gegen den
		// Spielcode geprueft (gleicher Code wie SE 1.5.97). Nur der Frame-Takt, keine Statistik-Hooks.
		WriteVfunc<PlayerUpdate>(RE::VTABLE_PlayerCharacter[0], 0xAF, "PlayerCharacter::Update (VR)");
#else
		// Papyrus-Hooks (VM Update/Tasklets/Overstressed) erst mit eingeschalteter Analyse, siehe InstallVMHooksOnce
		logger::info("Papyrus VM hooks not installed (only with analysis logging)");
		WriteVfunc<PlayerUpdate>(RE::VTABLE_PlayerCharacter[0], 0xAD, "PlayerCharacter::Update");
		WriteVfunc<CharacterUpdate>(RE::VTABLE_Character[0], 0xAD, "Character::Update");
#endif
	}

	void RegisterEvents()
	{
		if (const auto holder = RE::ScriptEventSourceHolder::GetSingleton()) {
			holder->AddEventSink<RE::TESCellFullyLoadedEvent>(EventSink::GetSingleton());
			holder->AddEventSink<RE::TESActivateEvent>(EventSink::GetSingleton());
			holder->AddEventSink<RE::TESOpenCloseEvent>(EventSink::GetSingleton());
		}
		if (const auto ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(EventSink::GetSingleton());
		}
		logger::info("Event sinks registered");
#ifndef SPS_VR
		if (const auto renderer = RE::BSGraphics::Renderer::GetSingleton()) {
			if (const auto swapChain = renderer->GetRuntimeData().renderWindows[0].swapChain) {
				REL::Relocation<std::uintptr_t> vtbl{ *reinterpret_cast<std::uintptr_t*>(swapChain) };
				VfuncHook::Write(vtbl, 8, Present::thunk, Present::func);
				logger::info("Hook installed: IDXGISwapChain::Present (vfunc 8) - wait time");
			}
		}
#endif
	}
}
