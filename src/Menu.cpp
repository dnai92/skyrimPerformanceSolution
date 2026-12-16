#include "Menu.h"

#include "Config.h"
#include "EngineTimers.h"
#include "Features.h"
#include "Occlusion.h"
#include "ShadowCulling.h"
#include "TextureStream.h"

#include "MenuApi.h"

namespace Menu
{
	namespace
	{
		// Sprache folgt der Spielsprache (Skyrim.ini sLanguage:General): GERMAN -> Deutsch, sonst Englisch
		bool g_german = false;

		bool DetectGerman()
		{
			const char* lang = nullptr;
			if (const auto ini = RE::INISettingCollection::GetSingleton()) {
				if (const auto setting = ini->GetSetting("sLanguage:General")) {
					lang = setting->GetString();
				}
			}
			std::string l = lang ? lang : "";
			std::ranges::transform(l, l.begin(), [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
			logger::info("Game language: {} -> menu {}", l.empty() ? "(unknown)" : l, l == "GERMAN" ? "German" : "English");
			return l == "GERMAN";
		}

		// Bereich im SKSE Menu Framework (links in der Liste)
		const std::string kSection = "Skyrim Performance Solution/";

		// Text je nach Sprache
		const char* T(const char* a_en, const char* a_de) noexcept { return g_german ? a_de : a_en; }

		void Tip(const char* a_text);

		// Meldung oben links im Spiel (Debug::Notification der Engine, SE 52050 / AE 52933 - Funktion offline geprueft)
		void Notify(const char* a_text)
		{
			using func_t = void(const char*, const char*, bool);
			static REL::Relocation<func_t> func{ RELOCATION_ID(52050, 52933) };
			func(a_text, nullptr, true);
		}

		// ---- Taste fuer den Hauptschalter: ImGui-Taste -> Windows-VK -> DirectInput-Scancode (wie das Spiel ihn meldet) ----
		extern "C" __declspec(dllimport) unsigned int __stdcall MapVirtualKeyW(unsigned int a_code, unsigned int a_mapType);

		unsigned int VirtualKeyOf(MenuApi::Key a_key) noexcept
		{
			using namespace MenuApi;
			const int k = a_key;
			if (k >= Key_0 && k <= Key_9) return '0' + (k - Key_0);
			if (k >= Key_A && k <= Key_Z) return 'A' + (k - Key_A);
			if (k >= Key_F1 && k <= Key_F24) return 0x70 + (k - Key_F1);
			if (k >= Key_Keypad0 && k <= Key_Keypad9) return 0x60 + (k - Key_Keypad0);
			switch (k) {
			case Key_Tab: return 0x09;
			case Key_LeftArrow: return 0x25;
			case Key_UpArrow: return 0x26;
			case Key_RightArrow: return 0x27;
			case Key_DownArrow: return 0x28;
			case Key_PageUp: return 0x21;
			case Key_PageDown: return 0x22;
			case Key_Home: return 0x24;
			case Key_End: return 0x23;
			case Key_Insert: return 0x2D;
			case Key_Delete: return 0x2E;
			case Key_Backspace: return 0x08;
			case Key_Space: return 0x20;
			case Key_Enter: return 0x0D;
			case Key_LeftCtrl: return 0xA2;
			case Key_RightCtrl: return 0xA3;
			case Key_LeftShift: return 0xA0;
			case Key_RightShift: return 0xA1;
			case Key_LeftAlt: return 0xA4;
			case Key_RightAlt: return 0xA5;
			case Key_Apostrophe: return 0xDE;
			case Key_Comma: return 0xBC;
			case Key_Minus: return 0xBD;
			case Key_Period: return 0xBE;
			case Key_Slash: return 0xBF;
			case Key_Semicolon: return 0xBA;
			case Key_Equal: return 0xBB;
			case Key_LeftBracket: return 0xDB;
			case Key_Backslash: return 0xDC;
			case Key_RightBracket: return 0xDD;
			case Key_GraveAccent: return 0xC0;
			case Key_CapsLock: return 0x14;
			case Key_ScrollLock: return 0x91;
			case Key_Pause: return 0x13;
			default: return 0;
			}
		}

		// Scancode im DirectInput-Format (erweiterte Tasten wie Pfeile/Bild auf: + 0x80); 0 = nicht zuordenbar
		std::uint32_t DikOf(MenuApi::Key a_key) noexcept
		{
			const auto vk = VirtualKeyOf(a_key);
			if (!vk) {
				return 0;
			}
			if (vk == 0x13) {
				return 0xC5;  // Pause: MapVirtualKey liefert E11D (= Strg rechts nach der Umrechnung unten)
			}
			const auto sc = MapVirtualKeyW(vk, 4);  // MAPVK_VK_TO_VSC_EX: 0xE0xx bei erweiterten Tasten
			if (!sc) {
				return 0;
			}
			// MapVirtualKey meldet "erweitert" (E0) nicht zuverlaessig: Bild auf kam als 0x49 = Ziffernblock 9 zurueck.
			// Diese Tasten teilen sich den Scancode mit dem Ziffernblock und sind immer erweitert.
			bool extended = (sc & 0xFF00) == 0xE000 || (sc & 0xFF00) == 0xE100;
			switch (vk) {
			case 0x21: case 0x22: case 0x23: case 0x24:  // Bild auf/ab, Ende, Pos1
			case 0x25: case 0x26: case 0x27: case 0x28:  // Pfeile
			case 0x2D: case 0x2E:                        // Einfg, Entf
			case 0xA3: case 0xA5:                        // Strg rechts, AltGr
				extended = true;
				break;
			default:
				break;
			}
			return (sc & 0x7F) | (extended ? 0x80u : 0u);
		}

		std::string KeyName(std::uint32_t a_dik)
		{
			char buf[64]{};
			const std::int32_t lparam = static_cast<std::int32_t>(((a_dik & 0x7F) << 16) | ((a_dik & 0x80) ? (1u << 24) : 0u));
			if (REX::W32::GetKeyNameTextA(lparam, buf, sizeof(buf)) > 0) {
				return buf;
			}
			return std::format("0x{:X}", a_dik);
		}

		bool g_capturingKey = false;

		void HotkeyPicker()
		{
			const auto current = Config::toggleKey.load();
			const auto label = g_capturingKey ? std::string(T("Press a key... (Esc = cancel)", "Taste drücken ... (Esc = abbrechen)")) :
			                   current == 0   ? std::string(T("No key", "Keine Taste")) :
			                                    KeyName(current);
			if (MenuApi::Button((label + "###hotkey").c_str())) {
				g_capturingKey = true;
			}
			MenuApi::SameLine();
			MenuApi::TextUnformatted(T("Hotkey for the master switch", "Taste für den Hauptschalter"));
			Tip(T("Click, then press the new key. Works immediately and is saved.", "Anklicken, dann die neue Taste drücken. Wirkt sofort und wird gespeichert."));
			if (current != 0 && !g_capturingKey) {
				MenuApi::SameLine();
				if (MenuApi::Button(T("No key###hotkeynone", "Keine Taste###hotkeynone"))) {
					Config::toggleKey.store(0);
					Config::MarkDirty();
					logger::info("Menu: hotkey removed");
				}
				Tip(T("The master switch then only works here in the menu.", "Der Hauptschalter geht dann nur noch hier im Menü."));
			}
			if (!g_capturingKey) {
				return;
			}
			MenuApi::SetNextFrameWantCaptureKeyboard(true);
			if (MenuApi::IsKeyPressed(MenuApi::Key_Escape, false)) {
				g_capturingKey = false;
			} else if (const auto key = MenuApi::FindPressedKey(); key != MenuApi::Key_None) {
				if (const auto dik = DikOf(key)) {
					Config::toggleKey.store(dik);
					Config::MarkDirty();
					logger::info("Menu: hotkey now {} (0x{:X})", KeyName(dik), dik);
				}
				g_capturingKey = false;
			}
		}

		void Tip(const char* a_text)
		{
			if (MenuApi::IsItemHovered()) {
				MenuApi::SetTooltip("%s", a_text);
			}
		}

		// Werte werden direkt in Config geaendert (die Spiel-Threads lesen einzelne Felder; kein Absturz-Risiko,
		// wie beim INI-Neuladen). Gespeichert wird verzoegert im Main-Thread.
		bool Toggle(const char* a_label, bool& a_value, const char* a_tip)
		{
			const bool changed = MenuApi::Checkbox(a_label, &a_value);
			Tip(a_tip);
			if (changed) {
				Config::MarkDirty();
			}
			return changed;
		}

		bool Slider(const char* a_label, float& a_value, float a_min, float a_max, const char* a_format, const char* a_tip)
		{
			const bool changed = MenuApi::SliderFloat(a_label, &a_value, a_min, a_max, a_format);
			Tip(a_tip);
			if (changed) {
				Config::MarkDirty();
			}
			return changed;
		}

		bool AtomicToggle(const char* a_label, std::atomic<bool>& a_value, const char* a_tip, bool a_save = true)
		{
			bool       v = a_value.load();
			const bool changed = MenuApi::Checkbox(a_label, &v);
			Tip(a_tip);
			if (changed) {
				a_value.store(v);
				if (a_save) {
					Config::MarkDirty();
				}
			}
			return changed;
		}

		void RuleControls(const char* a_id, Config::CullRule& a_rule, float a_maxDistance)
		{
			MenuApi::PushID(a_id);
			Slider(T("Min. distance", "Min. Entfernung"), a_rule.minDistance, 0.0f, a_maxDistance, "%.0f",
				T("Objects closer to the camera always keep their shadow (game units, 70 = 1 m).", "Näher an der Kamera behalten Objekte immer ihren Schatten (Spieleinheiten, 70 = 1 m)."));
			Slider(T("Max. object radius", "Max. Objektradius"), a_rule.maxRadius, 10.0f, 500.0f, "%.0f",
				T("Bigger objects always keep their shadow.", "Größere Objekte behalten immer ihren Schatten."));
			Slider(T("Min. apparent size", "Min. scheinbare Größe"), a_rule.minAngularSize, 0.001f, 0.1f, "%.3f",
				T("Radius / distance. Objects that appear smaller than this lose their shadow. Higher = more culling.",
					"Radius / Entfernung. Objekte, die kleiner erscheinen, verlieren ihren Schatten. Höher = mehr wird weggelassen."));
			MenuApi::PopID();
		}

		// jede Seite meldet ihr Zeichnen: so merkt Config, wann das Menue zu ist (sofort speichern)
		template <MenuApi::RenderFunction F>
		void __stdcall Tracked()
		{
			Config::NoteMenuFrame();
			F();
		}

		void __stdcall RenderOverview()
		{
			MenuApi::SeparatorText(T("Master switch", "Hauptschalter"));
			AtomicToggle(T("All optimizations active", "Alle Optimierungen aktiv"), Config::masterEnabled,
				T("Turns every optimization on/off at once (same as the hotkey, Page Up by default). Not saved - starts ON.",
					"Schaltet alle Optimierungen auf einmal an/aus (wie die Taste, Standard Bild auf). Wird nicht gespeichert - startet AN."),
				false);
			HotkeyPicker();
			MenuApi::TextWrapped("%s", T("Use this switch (or the hotkey) to compare FPS and look with and without SPS. The report in SPS.log (every minute) shows the numbers.",
											"Mit diesem Schalter (oder der Taste) FPS und Bild mit und ohne SPS vergleichen. Der Bericht in SPS.log (jede Minute) zeigt die Zahlen."));

			// Status der Engine-Eingriffe (andere Spielversion / andere Mod an derselben Stelle)
			{
				const auto list = Features::List();
				const auto off = std::ranges::count_if(list, [](const Features::Entry& e) { return !e.active; });
				const auto ver = REL::Module::get().version().string();
				if (off == 0) {
					MenuApi::TextWrapped("%s", std::format("{} {} - {}", T("Game version", "Spielversion"), ver,
													Features::TestedVersion()   ? T("tested, all functions active.", "getestet, alle Funktionen aktiv.") :
													Features::VerifiedVersion() ? T("code verified, all functions active.", "Code geprüft, alle Funktionen aktiv.") :
																				  T("not tested, but all functions passed their code check.", "nicht getestet, aber alle Funktionen haben ihre Code-Prüfung bestanden.")).c_str());
				} else {
					MenuApi::TextWrapped("%s", std::format("{} {}: {}", T("Game version", "Spielversion"), ver,
													T("these functions were switched off because the game code differs (see SPS.log):",
														"diese Funktionen wurden abgeschaltet, weil der Spielcode abweicht (siehe SPS.log):")).c_str());
					for (const auto& e : list) {
						if (!e.active) {
							MenuApi::BulletText("%s", (g_german ? e.nameDe : e.name).c_str());
						}
					}
				}
			}

			MenuApi::SeparatorText(T("Optimizations", "Optimierungen"));
			Toggle(T("Sun shadow culling", "Sonnenschatten kleiner Objekte weglassen"), Config::shadowCulling.enabled,
				T("Small, far objects do not cast sun shadows.", "Kleine, ferne Objekte werfen keinen Sonnenschatten."));
			Toggle(T("Torch / point light shadow culling", "Fackelschatten kleiner Objekte weglassen"), Config::pointLightCulling.enabled,
				T("Small, far objects do not cast shadows from torches and fires.", "Kleine, ferne Objekte werfen keinen Schatten von Fackeln und Feuern."));
			Toggle(T("Character shadow culling", "Figurenschatten in der Ferne weglassen"), Config::actorShadowCulling.enabled,
				T("Characters far away do not cast shadows.", "Weit entfernte Figuren werfen keinen Schatten."));
			Toggle(T("Small character parts cast no shadow", "Kleine Figurenteile ohne Schatten"), Config::actorPartShadowCulling.enabled,
				T("Rings, earrings, eyes, teeth and small armor parts of characters a few meters away cast no shadow (invisible at that distance). Saves draw calls in crowded places. Anniversary Edition only.",
					"Ringe, Ohrringe, Augen, Zähne und kleine Rüstungsteile von Figuren werfen ab wenigen Metern keinen Schatten (dort nicht zu sehen). Spart Draw Calls an vollen Orten. Nur Anniversary Edition."));
			Toggle(T("Skylighting culling (Community Shaders)", "Himmelslicht: kleine Objekte weglassen (Community Shaders)"), Config::skylightingCulling.enabled,
				T("Small objects are left out of the skylighting occlusion map.", "Kleine Objekte werden in der Himmelslicht-Karte weggelassen."));
			Toggle(T("Decal culling", "Ferne Bodendetails weglassen"), Config::decalCulling.enabled,
				T("Small decals (footprints, blood, dirt) far away are not drawn.", "Kleine Bodendetails (Fußspuren, Blut, Schmutz) in der Ferne werden nicht gezeichnet."));
			AtomicToggle(T("Hide occluded objects", "Verdeckte Objekte weglassen"), Config::occlusionCull,
				T("Objects completely hidden behind walls, houses or terrain are not drawn. Fine-tuning on the page Lights and scene.", "Objekte, die ganz hinter Mauern, Häusern oder Gelände verdeckt sind, werden nicht gezeichnet. Feineinstellung auf der Seite Licht und Szene."));
			Toggle(T("Shadow cache for static lights", "Schatten fester Lichter zwischenspeichern"), Config::lightShadowCache.enabled,
				T("Shadows of lights that do not move are kept, only characters and moving things are redrawn. Mainly for interiors. Switch off if shadows near fires pulse.",
					"Schatten von Lichtern, die sich nicht bewegen, werden aufbewahrt, nur Figuren und Bewegliches werden neu gezeichnet. Vor allem für Innenräume. Ausschalten, falls Schatten an Feuern pulsieren."));
			Toggle(T("Light assignment throttle", "Licht-Zuordnung drosseln"), Config::lightGather.enabled,
				T("Moving lights (torches, flickering lights) only search for the objects they light when they really moved.",
					"Bewegte Lichter (Fackeln, flackernde Lichter) suchen die beleuchteten Objekte nur neu, wenn sie sich wirklich bewegt haben."));
			Toggle(T("Subtree pruning", "Teilbäume überspringen"), Config::subtreePruning.enabled,
				T("Skips whole groups of objects in the shadow and skylighting passes when the group as a whole is already small and far enough to be culled. Same result, less work.",
					"Überspringt ganze Objektgruppen im Schatten- und Himmelslicht-Durchlauf, wenn schon die Gruppe als Ganzes klein und weit genug ist. Gleiches Ergebnis, weniger Arbeit."));
			Toggle(T("Texture streaming", "Textur-Streaming"), Config::textureStream.enabled,
				T("Textures of far objects are shrunk in VRAM and reloaded at full size when you come closer.",
					"Texturen ferner Objekte werden im VRAM verkleinert und bei Annäherung in voller Größe neu geladen."));

			MenuApi::SeparatorText(T("Optional (off by default)", "Optional (standardmäßig aus)"));
			MenuApi::TextWrapped("%s", T("Off by default. Depending on your setup and mods they can help, switch them off again if something looks wrong.", "Standardmäßig aus. Je nach System und Mods können sie helfen, bei Bildfehlern wieder ausschalten."));
			Toggle(T("Shadow instancing (optional)", "Gleiche Schatten bündeln (optional)"), Config::shadowInstancing.enabled,
				T("Draws identical simple meshes in sun shadows with one draw call. Small gain. Outdoors only (pauses in interiors). Takes effect after restarting the game. Switch off again if shadows or meshes flicker.", "Zeichnet gleiche einfache Objekte im Sonnenschatten in einem Durchgang. Kleiner Gewinn. Nur draußen (pausiert in Innenräumen). Wirkt erst nach einem Neustart des Spiels. Bei flackernden Schatten oder Objekten wieder ausschalten."));
			Toggle(T("Main view micro culling (optional)", "Winzige Objekte im Bild weglassen (optional)"), Config::mainViewCulling.enabled,
				T("Tiny far objects are not drawn at all. They can pop in.", "Winzige ferne Objekte werden gar nicht gezeichnet. Sie können aufploppen."));
			const bool farStagger = Occlusion::BottledStaggeredSunShadows();
			const bool farBlocked = Occlusion::BottledBlocksFarCache();
			if (farStagger) {
				MenuApi::TextWrapped("%s", T("Far shadow cache paused: Staggered Sun Shadows in Bottled Shaders (HiZ Occlusion Culling) already redraws the far sun shadows only every few frames. Turn it off there to use this cache instead (checked again at the next loading screen).",
												"Ferne Sonnenschatten pausiert: Staggered Sun Shadows in Bottled Shaders (HiZ Occlusion Culling) zeichnet die fernen Sonnenschatten bereits nur alle paar Bilder neu. Dort ausschalten, um stattdessen diesen Zwischenspeicher zu nutzen (wird beim nächsten Ladebildschirm neu geprüft)."));
			} else if (farBlocked) {
				MenuApi::TextWrapped("%s", T("Far shadow cache paused: Bottled Shaders is installed and has its own shadow optimizations. Allow it below to use both.",
												"Ferne Sonnenschatten pausiert: Bottled Shaders ist installiert und hat eigene Schatten-Optimierungen. Unten erlauben, um beide zu nutzen."));
			}
			MenuApi::BeginDisabled(farBlocked);
			Toggle(T("Far shadow cache (optional)", "Ferne Sonnenschatten zwischenspeichern (optional)"), Config::farShadowCache.enabled,
				T("Static objects (houses, rocks, trees) are drawn into the far sun shadows only when the sun or the view moves on; in between only characters and moving things are drawn. Outdoors this saves around 1,000 to 1,500 draw calls per frame and helps most on systems limited by draw calls. Far shadows shimmer less and follow the sun in small steps. Outdoors only (pauses in interiors). Anniversary Edition only. Switch off if far shadows flicker or are missing.",
					"Unbewegliche Objekte (Häuser, Felsen, Bäume) werden nur dann in die fernen Sonnenschatten gezeichnet, wenn Sonne oder Blick weiterwandern; dazwischen nur Figuren und Bewegliches. Spart draußen etwa 1.000 bis 1.500 Draw Calls pro Frame und hilft vor allem Systemen, die an Draw Calls hängen. Ferne Schatten flimmern weniger und folgen der Sonne in kleinen Schritten. Nur draußen (pausiert in Innenräumen). Nur Anniversary Edition. Ausschalten, falls ferne Schatten flackern oder fehlen."));
			MenuApi::EndDisabled();
			if (Occlusion::BottledInstalled() && !farStagger) {
				Toggle(T("Far shadow cache with Bottled Shaders anyway##far", "Ferne Sonnenschatten trotz Bottled Shaders zwischenspeichern##far"), Config::farShadowCache.allowWithBottled,
					T("Only if far shadows look right with both. Default off.", "Nur, wenn ferne Schatten mit beiden richtig aussehen. Standard aus."));
			}

			MenuApi::SeparatorText(T("Settings", "Einstellungen"));
			if (MenuApi::Button(T("Reset to defaults", "Auf Standard zurücksetzen"))) {
				Config::RequestReset();
			}
			Tip(T("Deletes SPS_User.ini and reloads the defaults from SPS.ini (takes up to 2 s).",
				"Löscht SPS_User.ini und lädt die Standardwerte aus SPS.ini (dauert bis zu 2 s)."));
			if (Config::analysis.load()) {
				MenuApi::TextWrapped("%s", T("Analysis logging is active (page Debug) and costs 2-4 ms per frame. Switch it off for normal play and FPS comparisons.",
												"Das Analyse-Protokoll ist aktiv (Seite Debug) und kostet 2-4 ms pro Bild. Für normales Spielen und FPS-Vergleiche ausschalten."));
			}
		}

		// Ausgenommene Texturarten trotzdem streamen (wird gespeichert: [TextureStream] iIncludeExcluded)
		void DebugInclude(const char* a_label, std::uint32_t a_bit, const char* a_tip)
		{
			const auto mask = TextureStream::GetDebugInclude();
			bool       v = (mask & a_bit) != 0;
			if (MenuApi::Checkbox(a_label, &v)) {
				TextureStream::SetDebugInclude(v ? (mask | a_bit) : (mask & ~a_bit));
				Config::MarkDirty();
			}
			Tip(a_tip);
		}

		// Textur-Build: nur Protokoll und Fadenkreuz-Pruefung (alle anderen Debug-Werkzeuge gehoeren zu fehlenden Funktionen)
		[[maybe_unused]] void __stdcall RenderDebugTextures()
		{
			MenuApi::SeparatorText(T("Logging", "Protokoll"));
			if (AtomicToggle(T("Analysis logging (costs performance)", "Analyse-Protokoll (kostet Leistung)"), Config::analysis,
					T("Detailed texture streaming report in SPS.log every 10 s. Only for troubleshooting. Not saved - always starts OFF.",
						"Ausführlicher Textur-Streaming-Bericht in SPS.log alle 10 s. Nur zur Fehlersuche. Wird nicht gespeichert - startet immer AUS."),
					false) &&
				Config::analysis.load()) {
				Notify(T("SPS: analysis logging ON (off again after restart)", "SPS: Analyse-Protokoll AN (nach Neustart wieder aus)"));
			}
			if (MenuApi::Button(T("Log textures under crosshair##dbg", "Texturen unter dem Fadenkreuz protokollieren##dbg"))) {
				TextureStream::RequestCenterProbe();
			}
			Tip(T("Writes the textures of the objects in the middle of the screen (path, original and current size) to SPS.log.",
				"Schreibt die Texturen der Objekte in der Bildmitte (Pfad, Original- und aktuelle Größe) in SPS.log."));
		}

		void __stdcall RenderDebug()
		{
			MenuApi::TextWrapped("%s", T("For troubleshooting and tests. Nothing on this page is saved unless it says so, everything else is off again after a restart.",
											"Für Fehlersuche und Tests. Nichts auf dieser Seite wird gespeichert, außer wo es dabeisteht. Alles andere ist nach einem Neustart wieder aus."));
			MenuApi::SeparatorText(T("Logging", "Protokoll"));
			if (AtomicToggle(T("Analysis logging (costs performance)", "Analyse-Protokoll (kostet Leistung)"), Config::analysis,
					T("Extra diagnostics in SPS.log (incl. detailed texture streaming report every 10 s). Costs 2-4 ms per frame - only for troubleshooting. Not saved - always starts OFF.",
						"Zusätzliche Diagnose in SPS.log (inkl. ausführlichem Textur-Streaming-Bericht alle 10 s). Kostet 2-4 ms pro Frame - nur zur Fehlersuche. Wird nicht gespeichert - startet immer AUS."),
					false) &&
				Config::analysis.load()) {
				Notify(T("SPS: analysis logging ON - costs performance (off again after restart)", "SPS: Analyse-Protokoll AN - kostet Leistung (nach Neustart wieder aus)"));
			}
			if (Config::analysis.load()) {
				MenuApi::TextWrapped("%s", T("Analysis logging is active and costs 2-4 ms per frame. Switch it off for normal play and FPS comparisons.",
												"Das Analyse-Protokoll ist aktiv und kostet 2-4 ms pro Bild. Für normales Spielen und FPS-Vergleiche ausschalten."));
			}

			if (MenuApi::Button(T("Log textures under crosshair##dbg", "Texturen unter dem Fadenkreuz protokollieren##dbg"))) {
				TextureStream::RequestCenterProbe();
			}
			Tip(T("Writes the textures of the objects in the middle of the screen (path, original and current size) to SPS.log.",
				"Schreibt die Texturen der Objekte in der Bildmitte (Pfad, Original- und aktuelle Größe) in SPS.log."));

			MenuApi::SeparatorText(T("Far shadow cache: trees (test)", "Ferne Sonnenschatten: Bäume (Test)"));
			{
				float v = ShadowCulling::GetFarTreeStaticDistance();
				if (MenuApi::SliderFloat(T("Trees count as still from##farTrees", "Bäume gelten als unbewegt ab##farTrees"), &v, 0.0f, 12000.0f, v > 0.0f ? "%.0f" : T("never", "nie"))) {
					ShadowCulling::SetFarTreeStaticDistance(v < 250.0f ? 0.0f : std::round(v / 250.0f) * 250.0f);
				}
				Tip(T("Trees only sway in the wind near you. From this distance (game units, ~70 per meter) their far sun shadows are cached like rocks and houses. Too low: tree shadows freeze or jump. 0 = never. Default from SPS.ini (fTreesStillFrom, 2000). Not saved, for testing.",
					"Bäume bewegen sich nur in deiner Nähe im Wind. Ab dieser Entfernung (Einheiten, ~70 pro Meter) werden ihre fernen Sonnenschatten wie Felsen und Häuser zwischengespeichert. Zu klein: Baumschatten frieren ein oder springen. 0 = nie. Standard aus SPS.ini (fTreesStillFrom, 2000). Wird nicht gespeichert, zum Testen."));
			}

			MenuApi::SeparatorText(T("Developer tests", "Entwickler-Tests"));
			Toggle(T("Depth pre-pass culling", "Tiefenvorpass: kleine Objekte weglassen"), Config::depthPrepassCulling.enabled,
				T("For testing only, can make whole objects disappear. Default OFF (saved).", "Nur zum Testen, kann ganze Objekte verschwinden lassen. Standard AUS (wird gespeichert)."));

			MenuApi::SeparatorText(T("Main view micro culling (diagnostics)", "Winzige Objekte weglassen (Diagnose)"));
			if (MenuApi::Button(T("Save list of left out objects##micro", "Liste weggelassener Objekte speichern##micro"))) {
				ShadowCulling::RequestMicroCullList();
				Notify(T("SPS: list of left out objects is being recorded (30 frames)", "SPS: Liste weggelassener Objekte wird aufgenommen (30 Frames)"));
			}
			Tip(T("Writes all objects that micro culling and far decal culling leave out in the main view over the next 30 frames to SPS_MicroCulled_N.csv next to SPS.log (name, reference, parent nodes, size, distance).",
				"Schreibt alle Objekte, die Mikro-Culling und ferne Decals in den nächsten 30 Frames im Hauptbild weglassen, nach SPS_MicroCulled_N.csv neben SPS.log (Name, Referenz, übergeordnete Knoten, Größe, Abstand)."));

			MenuApi::SeparatorText(T("Optional features (measurement)", "Optionale Funktionen (Messung)"));
			if (EngineTimers::BetaABRunning()) {
				MenuApi::TextWrapped("%s", T("Measurement running (3 min) - close the menu and stand still or walk the same route.",
												"Messung läuft (3 min) - Menü schließen und stehen bleiben oder dieselbe Strecke laufen."));
			} else if (MenuApi::Button(T("Measure hide occluded objects and shadow cache (3 min)##beta", "Verdeckung und Schatten-Cache messen (3 min)##beta"))) {
				EngineTimers::StartBetaAB();
			}
			Tip(T("Rotates every 15 s between both off, only hide occluded objects, only shadow cache and both, and writes frame time and FPS of each to SPS.log ([Beta-AB]). Your settings are restored afterwards.",
				"Wechselt alle 15 s zwischen beide aus, nur Verdeckung, nur Schatten-Cache und beide und schreibt Frame-Zeit und FPS je Variante in SPS.log ([Beta-AB]). Deine Einstellungen werden danach wiederhergestellt."));

			if (!EngineTimers::BetaABRunning() && MenuApi::Button(T("Measure far shadow cache (2 min)##far", "Fernen Schatten-Cache messen (2 min)##far"))) {
				EngineTimers::StartFarAB();
			}
			Tip(T("Switches the far shadow cache off and on every 15 s and writes frame time and FPS of both to SPS.log ([Beta-AB]). Stand still outdoors in daylight. Your setting is restored afterwards.",
				"Schaltet den fernen Schatten-Cache alle 15 s aus und an und schreibt Frame-Zeit und FPS beider Varianten in SPS.log ([Beta-AB]). Draußen bei Tageslicht stehen bleiben. Deine Einstellung wird danach wiederhergestellt."));

			MenuApi::SeparatorText(T("Skylighting culling (measurement)", "Himmelslicht-Culling (Messung)"));
			if (!EngineTimers::PrecipTimerInstalled()) {
				MenuApi::TextWrapped("%s", T("Needs bEngineProbes = true in SPS.ini [General] and a game restart.",
												"Braucht bEngineProbes = true in SPS.ini [General] und einen Neustart des Spiels."));
			} else if (EngineTimers::SkylightABRunning()) {
				MenuApi::TextWrapped("%s", T("Measurement running (2.5 min) - close the menu and stand still or walk the same route.",
												"Messung läuft (2,5 min) - Menü schließen und stehen bleiben oder dieselbe Strecke laufen."));
			} else if (MenuApi::Button(T("Measure skylighting culling (2.5 min)##sky", "Himmelslicht-Culling messen (2,5 min)##sky"))) {
				EngineTimers::StartSkylightAB();
			}
			Tip(T("Rotates every 15 s between off, single objects only and single objects plus whole groups, and writes the time of the rain/sky map for each to SPS.log ([Skylight-AB]).",
				"Wechselt alle 15 s zwischen aus, nur einzelnen Objekten und einzelnen Objekten plus ganzen Gruppen und schreibt die Zeit der Regen-/Himmelskarte je Variante in SPS.log ([Skylight-AB])."));

			MenuApi::SeparatorText(T("Hiding occluded objects (diagnostics)", "Verdeckte Objekte weglassen (Diagnose)"));
			AtomicToggle(T("Measure hidden objects##occ", "Verdeckte Objekte messen##occ"), Config::occlusionProbe,
				T("Counts how many objects in the main view are hidden behind the depth of the previous frame and writes it to SPS.log every minute. Nothing is left out.",
					"Zählt, wie viele Objekte im Hauptbild hinter der Tiefe des vorigen Bildes verdeckt sind, und schreibt das jede Minute in SPS.log. Es wird nichts weggelassen."),
				false);
			{
				bool mainDepth = Config::occlusionDepthSource.load() == 1;
				if (MenuApi::Checkbox(T("Use final depth buffer instead of pre-pass copy##occ", "Fertigen Tiefenpuffer statt Kopie nach dem Vorpass nutzen##occ"), &mainDepth)) {
					Config::occlusionDepthSource.store(mainDepth ? 1 : 0);
				}
				Tip(T("Cross-check for the occlusion test: which depth image the test uses.", "Gegentest für den Verdeckungs-Test: welches Tiefenbild verwendet wird."));
			}
			if (MenuApi::Button(T("Save depth image##occ", "Tiefenbild speichern##occ"))) {
				Occlusion::RequestDepthDump();
			}
			Tip(T("Writes the current depth image of the occlusion test next to SPS.log (SPS_OcclusionDepth_N.pgm). Take a screenshot at the same time.",
				"Schreibt das aktuelle Tiefenbild des Verdeckungs-Tests neben SPS.log (SPS_OcclusionDepth_N.pgm). Gleichzeitig einen Screenshot machen."));
		}

		// Verdeckte Objekte weglassen (bis 1.0.67 Beta auf eigener Seite, seit 1.0.68 Standard an, Seite Licht und Szene)
		void OcclusionSettings()
		{
			MenuApi::SeparatorText(T("Hide occluded objects", "Verdeckte Objekte weglassen"));
			// Bottled-HiZ aktiv: Schalter ausgegraut statt scheinbar an (Nexus jimb111, 1.0.71) - die Einstellung bleibt, damit
			// SPS von selbst wieder weglaesst, sobald Bottleds HiZ aus ist
			const bool occBlocked = Occlusion::BottledHiZActive() && !Config::occlAllowWithBottled.load();
			if (occBlocked) {
				MenuApi::TextWrapped("%s", T("Paused: Bottled Shaders HiZ Occlusion Culling is active and already hides occluded objects (both would test every object). SPS hides again by itself once it is off in Bottled Shaders.",
												"Pausiert: Die HiZ-Verdeckung von Bottled Shaders ist aktiv und lässt verdeckte Objekte bereits weg (beide würden jedes Objekt prüfen). SPS lässt von selbst wieder weg, sobald sie in Bottled Shaders aus ist."));
			}
			MenuApi::BeginDisabled(occBlocked);
			AtomicToggle(T("Enabled##occ", "Aktiv##occ"), Config::occlusionCull,
				T("Objects in the main view that are completely hidden behind walls, houses or terrain are not drawn. A small depth image of the previous frame, moved to the current view, decides what is hidden. Shadows, reflections and water are never affected. Saves draw calls in cities, the effect on FPS depends on your setup. Switch off if objects pop in. Default ON.",
					"Objekte im Hauptbild, die ganz hinter Mauern, Häusern oder Gelände verdeckt sind, werden nicht gezeichnet. Ein kleines Tiefenbild des vorigen Bildes, umgerechnet auf den aktuellen Blick, entscheidet, was verdeckt ist. Schatten, Spiegelungen und Wasser sind nie betroffen. Spart Draw Calls in Städten, wie viel FPS das bringt, hängt vom System ab. Ausschalten, falls Objekte aufploppen. Standard AN."));
			MenuApi::EndDisabled();
			if (Occlusion::BottledHiZActive()) {
				AtomicToggle(T("Hide with Bottled Shaders HiZ anyway##occ", "Trotz Bottled-Shaders-HiZ weglassen##occ"), Config::occlAllowWithBottled,
					T("Only for comparisons. Default off.", "Nur für Vergleiche. Standard aus."));
			}
			AtomicToggle(T("Follow the camera##occ", "Der Kamera folgen##occ"), Config::occlReproject,
				T("The depth image is moved to the current view on a helper thread, so objects are also hidden while turning and walking. Off = old way (pauses while the camera moves, see the pause settings). Default on.",
					"Das Tiefenbild wird in einem Hilfsthread auf den aktuellen Blick umgerechnet, so wird auch beim Drehen und Laufen weggelassen. Aus = alter Weg (pausiert, solange sich die Kamera bewegt, siehe Pause-Einstellungen). Standard an."));
			MenuApi::TextWrapped("%s", T("Fine-tuning (only change if you know why):", "Feineinstellung (nur ändern, wenn du weißt warum):"));
			{
				const auto tune = [](const char* a_label, std::atomic<float>& a_v, float a_min, float a_max, const char* a_fmt, const char* a_tip) {
					float v = a_v.load();
					if (MenuApi::SliderFloat(a_label, &v, a_min, a_max, a_fmt)) {
						a_v.store(v);
						Config::MarkDirty();
					}
					Tip(a_tip);
				};
				const auto tuneInt = [](const char* a_label, std::atomic<std::uint32_t>& a_v, float a_min, float a_max, const char* a_fmt, const char* a_tip) {
					float v = static_cast<float>(a_v.load());
					if (MenuApi::SliderFloat(a_label, &v, a_min, a_max, a_fmt)) {
						a_v.store(static_cast<std::uint32_t>(v + 0.5f));
						Config::MarkDirty();
					}
					Tip(a_tip);
				};
				tune(T("Pause from camera turn##occ", "Pause ab Kameradrehung##occ"), Config::occlTurnDeg, 0.5f, 20.0f, "%.1f°",
					T("Only with Follow the camera off. Hiding pauses while the camera has turned more than this since the depth image. Higher = hides more often, but objects may pop in when turning fast. Default 2.",
						"Nur mit Der Kamera folgen aus. Weglassen pausiert, solange sich die Kamera seit dem Tiefenbild weiter gedreht hat. Höher = öfter weglassen, beim schnellen Drehen können aber Objekte aufploppen. Standard 2."));
				tune(T("Pause from movement##occ", "Pause ab Bewegung##occ"), Config::occlMoveUnits, 0.0f, 512.0f, "%.0f",
					T("Only with Follow the camera off. Same for moving (game units, 64 = about 1 m). Default 64.", "Nur mit Der Kamera folgen aus. Dasselbe für Bewegung (Spieleinheiten, 64 = etwa 1 m). Standard 64."));
				tune(T("Safety margin %##occ", "Sicherheitsabstand %##occ"), Config::occlMarginPct, 0.0f, 20.0f, "%.1f %%",
					T("An object only counts as hidden if it is this much farther away than what covers it. Default 2.", "Ein Objekt gilt nur als verdeckt, wenn es um so viel weiter weg ist als das, was davor liegt. Standard 2."));
				tune(T("Safety margin units##occ", "Sicherheitsabstand Einheiten##occ"), Config::occlMarginUnits, 0.0f, 256.0f, "%.0f",
					T("Plus this fixed distance. Default 16.", "Plus dieser feste Abstand. Standard 16."));
				tuneInt(T("Hidden in images in a row##occ", "Verdeckt in Bildern hintereinander##occ"), Config::occlStreak, 1.0f, 4.0f, "%.0f",
					T("How many depth images in a row an object must be hidden before it is left out. 1 = immediately. Default 2.",
						"In so vielen Tiefenbildern hintereinander muss ein Objekt verdeckt sein, bevor es weggelassen wird. 1 = sofort. Standard 2."));
				tuneInt(T("Max. size on screen (tiles)##occ", "Max. Größe im Bild (Kacheln)##occ"), Config::occlMaxTiles, 256.0f, 36864.0f, "%.0f",
					T("Only with Follow the camera off (otherwise every size is checked cheaply). Larger objects are not checked (the whole image has 36864 tiles). Higher = big objects like houses can be left out too, the check costs a bit more. Default 4096.",
						"Nur mit Der Kamera folgen aus (sonst wird jede Größe günstig geprüft). Größere Objekte werden nicht geprüft (das ganze Bild hat 36864 Kacheln). Höher = auch große Objekte wie Häuser können wegfallen, die Prüfung kostet etwas mehr. Standard 4096."));
				AtomicToggle(T("Hide at draw time##occ", "Erst beim Zeichnen weglassen##occ"), Config::occlDrawFilter,
					T("Hidden objects are set up by the game as usual and only their draws are skipped. Off = old way (not drawn at all), only for comparison. Not saved.",
						"Verdeckte Objekte werden vom Spiel normal angemeldet, nur ihre Draws fallen weg. Aus = alter Weg (gar nicht angemeldet), nur zum Vergleich. Wird nicht gespeichert."),
					false);
				AtomicToggle(T("Never hide characters##occ", "Figuren nie weglassen##occ"), Config::occlSkipSkinned,
					T("Characters and other animated meshes are never left out (their bounds lag behind the animation). Default on.",
						"Figuren und andere animierte Meshes werden nie weggelassen (ihre Hülle hinkt der Animation hinterher). Standard an."));
				if (MenuApi::Button(T("Defaults##occ", "Standardwerte##occ"))) {
					Config::occlTurnDeg.store(2.0f);
					Config::occlMoveUnits.store(64.0f);
					Config::occlMarginPct.store(2.0f);
					Config::occlMarginUnits.store(16.0f);
					Config::occlStreak.store(2);
					Config::occlMaxTiles.store(4096);
					Config::occlSkipSkinned.store(true);
					Config::occlReproject.store(true);
					Config::MarkDirty();
				}
			}
		}

		void __stdcall RenderShadows()
		{
			MenuApi::SeparatorText(T("Sun shadow culling", "Sonnenschatten kleiner Objekte weglassen"));
			Toggle(T("Enabled##sun", "Aktiv##sun"), Config::shadowCulling.enabled,
				T("Small, far objects do not cast sun shadows.", "Kleine, ferne Objekte werfen keinen Sonnenschatten."));
			RuleControls("sun", Config::shadowCulling, 5000.0f);
			float elevation = Config::sunMinElevation.load();
			if (Slider(T("Only above sun elevation (deg)", "Nur ab Sonnenhöhe (Grad)"), elevation, 0.0f, 60.0f, "%.0f",
					T("With a low sun shadows get long - below this elevation nothing is culled.", "Bei tiefer Sonne werden Schatten lang - darunter wird nichts weggelassen."))) {
				Config::sunMinElevation.store(elevation);
			}

			MenuApi::SeparatorText(T("Torch / point light shadow culling", "Fackelschatten kleiner Objekte weglassen"));
			Toggle(T("Enabled##point", "Aktiv##point"), Config::pointLightCulling.enabled,
				T("Small, far objects do not cast shadows from torches and fires.", "Kleine, ferne Objekte werfen keinen Schatten von Fackeln und Feuern."));
			AtomicToggle(T("Also in interiors##point", "Auch in Innenräumen##point"), Config::pointLightInteriors,
				T("Interiors are lit almost only by torches and fires, missing shadows are noticeable there. Off = full torch shadows indoors.",
					"Innenräume werden fast nur von Fackeln und Feuern beleuchtet, fehlende Schatten fallen dort auf. Aus = in Innenräumen volle Fackelschatten."));
			RuleControls("point", Config::pointLightCulling, 5000.0f);

			MenuApi::SeparatorText(T("Shadow cache for static lights", "Schatten fester Lichter zwischenspeichern"));
			const bool lcacheBlocked = Occlusion::BottledBlocksLightCache();
			if (lcacheBlocked) {
				MenuApi::TextWrapped("%s", T("Paused: Bottled Shaders is installed, with it shadows in interiors flickered. Allow it below to use both.",
												"Pausiert: Bottled Shaders ist installiert, damit flackerten Schatten in Innenräumen. Unten erlauben, um beide zu nutzen."));
			}
			MenuApi::BeginDisabled(lcacheBlocked);
			Toggle(T("Enabled##lcache", "Aktiv##lcache"), Config::lightShadowCache.enabled,
				T("Shadow maps of lights that do not move (wall lamps, fireplaces) are kept: only characters, moving objects and trees in the wind are drawn again each frame. Lights that drift or change their radius are rebuilt. Mainly for interiors with many lights. Switch off if shadows near fires pulse.",
					"Schattenkarten von Lichtern, die sich nicht bewegen (Wandleuchter, Kamine), werden aufbewahrt: Jeden Frame werden nur Figuren, Bewegliches und Bäume im Wind neu gezeichnet. Lichter, die wandern oder ihren Radius ändern, werden neu aufgebaut. Vor allem für Innenräume mit vielen Lichtern. Ausschalten, falls Schatten an Feuern pulsieren."));
			MenuApi::EndDisabled();
			if (Occlusion::BottledInstalled()) {
				Toggle(T("Use with Bottled Shaders anyway##lcache", "Trotz Bottled Shaders verwenden##lcache"), Config::lightShadowCache.allowWithBottled,
					T("Only if shadows near lights do not flicker in interiors. Default off.", "Nur, wenn Schatten an Lichtern in Innenräumen nicht flackern. Standard aus."));
			}

			MenuApi::SeparatorText(T("Character shadow culling", "Figurenschatten in der Ferne weglassen"));
			Toggle(T("Enabled##actor", "Aktiv##actor"), Config::actorShadowCulling.enabled,
				T("Characters far away do not cast shadows.", "Weit entfernte Figuren werfen keinen Schatten."));
			Slider(T("From distance##actor", "Ab Entfernung##actor"), Config::actorShadowCulling.minDistance, Config::ActorShadowCulling::kMinAllowed, 8000.0f, "%.0f",
				T("Characters farther away than this lose their shadow (3500 = ~50 m default, 2100 = ~30 m minimum).",
					"Weiter entfernte Figuren verlieren ihren Schatten (3500 = ~50 m Standard, 2100 = ~30 m Minimum)."));
			Toggle(T("Also torch shadows##actor", "Auch Fackelschatten##actor"), Config::actorShadowCulling.pointLights,
				T("Also leave out character shadows cast by torches and fires.", "Auch Figurenschatten von Fackeln und Feuern weglassen."));

			MenuApi::SeparatorText(T("Shadow instancing (optional)", "Gleiche Schatten bündeln (optional)"));
			Toggle(T("Enabled##inst", "Aktiv##inst"), Config::shadowInstancing.enabled,
				T("Draws identical simple meshes in sun shadows with one draw call. Small gain, off by default. Outdoors only (pauses in interiors). Takes effect after restarting the game. Switch off again if shadows or meshes flicker.", "Zeichnet gleiche einfache Objekte im Sonnenschatten in einem Durchgang. Kleiner Gewinn, standardmäßig aus. Nur draußen (pausiert in Innenräumen). Wirkt erst nach einem Neustart des Spiels. Bei flackernden Schatten oder Objekten wieder ausschalten."));
		}

		void RenderLightsAndPruning()
		{
			MenuApi::SeparatorText(T("Light assignment throttle", "Licht-Zuordnung drosseln"));
			Toggle(T("Enabled##light", "Aktiv##light"), Config::lightGather.enabled,
				T("Moving lights only search for the objects they light when they really moved.", "Bewegte Lichter suchen die beleuchteten Objekte nur neu, wenn sie sich wirklich bewegt haben."));
			Slider(T("Min. movement", "Min. Bewegung"), Config::lightGather.minMove, 1.0f, 64.0f, "%.0f",
				T("A light searches again when it moved at least this far (game units). Flickering moves lights only a little.",
					"Ein Licht sucht neu, wenn es sich mindestens so weit bewegt hat (Spieleinheiten). Flackern bewegt Lichter nur wenig."));
			Slider(T("Min. radius change", "Min. Radiusänderung"), Config::lightGather.minRadiusChange, 1.0f, 128.0f, "%.0f",
				T("... or its radius changed by this much ...", "... oder sein Radius sich um so viel geändert hat ..."));
			Slider(T("Max. age (ms)", "Max. Alter (ms)"), Config::lightGather.maxAgeMs, 16.0f, 1000.0f, "%.0f",
				T("... or the last search is older than this. Lower = characters walking past get lit sooner.",
					"... oder die letzte Suche älter ist. Niedriger = vorbeilaufende Figuren werden früher beleuchtet."));

			MenuApi::SeparatorText(T("Subtree pruning", "Teilbäume überspringen"));
			Toggle(T("Enabled##prune", "Aktiv##prune"), Config::subtreePruning.enabled,
				T("Skips whole groups of objects in culling passes when the group as a whole already meets the culling rule.",
					"Überspringt ganze Objektgruppen, wenn schon die Gruppe als Ganzes die Regel erfüllt."));
			Toggle(T("Sun / moon shadows##prune", "Sonnen-/Mondschatten##prune"), Config::subtreePruning.sun,
				T("Apply in the sun (moon at night) shadow pass.", "Im Schattendurchlauf der Sonne (nachts Mond) anwenden."));
			Toggle(T("Rain / skylighting map##prune", "Regen-/Himmelslicht-Karte##prune"), Config::subtreePruning.precip,
				T("Apply in the precipitation / skylighting occlusion pass.", "Im Durchlauf für Regen und Himmelslicht anwenden."));

		}

		void __stdcall RenderTextures()
		{
			if (TextureStream::OtherDownscalerLoaded()) {
				MenuApi::TextWrapped("%s", T("Texture Downscaler is installed. Together with it textures could turn black once SPS started to shrink them, so texture streaming stays off unless you allow it here.",
												"Texture Downscaler ist installiert. Zusammen mit ihm konnten Texturen schwarz werden, sobald SPS sie verkleinert. Deshalb bleibt das Textur-Streaming aus, solange du es hier nicht erlaubst."));
				Toggle(T("Stream textures with Texture Downscaler##ts", "Mit Texture Downscaler trotzdem streamen##ts"), Config::textureStream.allowWithDownscaler,
					T("Only if you have no black or broken textures with both. Default OFF (saved).", "Nur, wenn bei dir mit beiden keine schwarzen oder kaputten Texturen auftreten. Standard AUS (wird gespeichert)."));
				if (TextureStream::OtherDownscalerBlocks()) {
					MenuApi::TextWrapped("%s", T("Texture streaming is currently off because of Texture Downscaler.", "Textur-Streaming ist wegen Texture Downscaler gerade aus."));
				}
			}
			Toggle(T("Downscale distant textures##ts", "Ferne Texturen verkleinern##ts"), Config::textureStream.enabled,
				T("Textures of far objects (also behind you) are shrunk in VRAM and reloaded at full size from disk when you come closer. Files are never changed. Off = everything goes back to full size.",
					"Texturen ferner Objekte (auch hinter dir) werden im VRAM verkleinert und bei Annäherung in voller Größe von der Platte neu geladen. Dateien werden nie verändert. Aus = alles wieder in voller Größe."));
			{
				std::uint64_t usage = 0, budget = 0;
				TextureStream::GetVram(usage, budget);
				if (budget > 0) {
					MenuApi::Text(T("VRAM: %.1f of %.1f GB (%.0f %%)", "VRAM: %.1f von %.1f GB (%.0f %%)"), usage / 1073741824.0, budget / 1073741824.0, 100.0 * usage / budget);
				}
			}
			{
				// Modus als Auswahl statt Schalter: welche Regler gelten, haengt davon ab (Review 1.0.69)
				const char* modes[] = { T("Always, by distance", "Immer, nach Entfernung"), T("Only when VRAM gets full", "Nur wenn der VRAM knapp wird") };
				int         mode = Config::textureStream.budgetMode ? 1 : 0;
				if (MenuApi::HasCombo()) {
					if (MenuApi::Combo(T("Mode##ts", "Modus##ts"), &mode, modes, 2)) {
						Config::textureStream.budgetMode = mode == 1;
						Config::MarkDirty();
					}
				} else {
					Toggle(T("Only when VRAM gets full##ts", "Nur wenn der VRAM knapp wird##ts"), Config::textureStream.budgetMode, "");
				}
				Tip(T("Always: textures of far objects are shrunk as soon as they are far enough away. Only when VRAM gets full: nothing happens until less than 'Keep free' of the video memory Windows grants the game is free. With enough VRAM nothing is spent.",
					"Immer: Texturen ferner Objekte werden verkleinert, sobald sie weit genug weg sind. Nur wenn der VRAM knapp wird: nichts passiert, bis vom Grafikspeicher, den Windows dem Spiel zuteilt, weniger als 'Frei halten' frei ist. Mit genug VRAM kostet es nichts."));
			}

			MenuApi::SeparatorText(T("VRAM reserve (only when VRAM gets full)", "VRAM-Puffer (nur wenn der VRAM knapp wird)"));
			MenuApi::BeginDisabled(!Config::textureStream.budgetMode);
			{
				// feste 256-MB-Stufen (Regler ueber den Index - frei gezogen landeten Zwischenwerte im Regler)
				int  step = std::clamp(static_cast<int>(std::lround(Config::textureStream.reserveMB / 256.0f)), 1, 24);
				const auto text = std::format("{} MB", step * 256);
				float      v = static_cast<float>(step);
				if (MenuApi::SliderFloat(T("Keep free##ts", "Frei halten##ts"), &v, 1.0f, 24.0f, text.c_str())) {
					step = std::clamp(static_cast<int>(std::lround(v)), 1, 24);
					Config::textureStream.reserveMB = step * 256.0f;
					Config::MarkDirty();
				}
				Tip(T("Downscaling starts when less VRAM than this is free. It absorbs sudden jumps (doors, new cells, turning around). Smaller = VRAM used more fully, larger = fewer overflows. 1024 MB fits most setups.",
					"Verkleinert wird, sobald weniger VRAM frei ist. Der Puffer fängt plötzliche Sprünge ab (Türen, neue Zellen, Umdrehen). Kleiner = VRAM voller ausgenutzt, größer = seltener Überlauf. 1024 MB passt für die meisten."));
			}
			{
				float recommend = 0.0f, jump = 0.0f;
				if (TextureStream::ReserveRecommendation(recommend, jump)) {
					MenuApi::TextWrapped(T("Recommended for your setup: %.0f MB (largest VRAM jump so far: %.1f GB within 3 s)", "Empfehlung für dein Setup: %.0f MB (größter VRAM-Sprung bisher: %.1f GB in 3 s)"),
						recommend, jump / 1024.0f);
				} else {
					MenuApi::TextWrapped("%s", T("Recommendation after a few minutes of play (SPS measures how much the VRAM jumps when you enter areas or turn around).",
													"Empfehlung nach ein paar Minuten Spielzeit (SPS misst, wie stark der VRAM beim Betreten von Gebieten oder Umdrehen springt)."));
				}
			}
			Toggle(T("Refill VRAM when there is room##ts", "VRAM wieder auffüllen, wenn Platz ist##ts"), Config::textureStream.refill,
				T("When clearly more than the reserve is free, downscaled textures are reloaded at full size again (most needed first).",
					"Ist deutlich mehr als der Puffer frei, werden verkleinerte Texturen wieder voll geladen (die meistgebrauchten zuerst)."));
			MenuApi::BeginDisabled(!Config::textureStream.refill);
			{
				int  step = std::clamp(static_cast<int>(std::lround(Config::textureStream.refillGapMB / 256.0f)), 1, 16);
				const auto text = std::format("{} MB", step * 256);
				float      v = static_cast<float>(step);
				if (MenuApi::SliderFloat(T("Gap until refilling##ts", "Abstand bis zum Wiederauffüllen##ts"), &v, 1.0f, 16.0f, text.c_str())) {
					step = std::clamp(static_cast<int>(std::lround(v)), 1, 16);
					Config::textureStream.refillGapMB = step * 256.0f;
					Config::MarkDirty();
				}
				Tip(T("Added on top of 'Keep free'. Downscaled textures are only reloaded at full size when that much is free. The gap keeps textures from going back and forth. Most users do not need to change it.",
					"Kommt zu 'Frei halten' hinzu. Erst wenn so viel frei ist, werden verkleinerte Texturen wieder voll geladen. Der Abstand verhindert, dass Texturen hin und her wechseln. Die meisten müssen ihn nicht ändern."));
				// beide Schwellen im Klartext (Regler 2 ist ein Abstand, kein eigener Grenzwert - verwirrte im Test)
				const auto keep = static_cast<int>(Config::textureStream.reserveMB), refillAt = keep + static_cast<int>(Config::textureStream.refillGapMB);
				MenuApi::TextWrapped("%s", (g_german ? std::format("Verkleinern, wenn weniger als {} MB frei sind. Wieder voll laden, wenn mehr als {} MB frei sind.", keep, refillAt) :
				                                       std::format("Downscale when less than {} MB is free. Reload at full size when more than {} MB is free.", keep, refillAt)).c_str());
				MenuApi::TextWrapped("%s", T("Most users only need 'Keep free'. Leave the gap at its default.", "Die meisten brauchen nur 'Frei halten'. Den Abstand am besten auf Standard lassen."));
			}
			MenuApi::EndDisabled();
			MenuApi::EndDisabled();

			MenuApi::SeparatorText(T("Quality and loading", "Qualität und Laden"));
			Slider(T("RAM buffer (MB)##ts", "RAM-Puffer (MB)##ts"), Config::textureStream.ramCacheMB, 0.0f, 8192.0f, "%.0f",
				T("Texture data that was reloaded stays in RAM up to this size, so the next reload needs no disk access. Least recently used is dropped first. 0 = off.",
					"Neu geladene Texturdaten bleiben bis zu dieser Größe im RAM, das nächste Neuladen braucht dann keinen Plattenzugriff. Am längsten nicht gebrauchte fliegen zuerst raus. 0 = aus."));
			Toggle(T("Load at remembered size##ts", "Gleich in gemerkter Größe laden##ts"), Config::textureStream.loadReduced,
				T("The size a texture needed last time (also in earlier sessions) is used directly when the game loads it again. Less VRAM peak and loading when entering areas.",
					"Die zuletzt benötigte Größe einer Textur (auch aus früheren Sitzungen) wird direkt beim Laden verwendet. Weniger VRAM-Spitze und Laden beim Betreten von Gebieten."));
			Slider(T("Safety factor##ts", "Sicherheitsfaktor##ts"), Config::textureStream.safetyFactor, 1.0f, 4.0f, "%.1f",
				T("Needed texture size = size on screen x this factor. Higher = sharper, less saving.",
					"Benötigte Texturgröße = Größe auf dem Bildschirm x Faktor. Höher = schärfer, weniger Ersparnis."));
			{
				// Untergrenze in festen Stufen 256 / 512 / 1K / 2K / 4K (Regler ueber den Index, Anzeige als Text)
				static constexpr float kMins[] = { 256.0f, 512.0f, 1024.0f, 2048.0f, 4096.0f };
				const char*            names[] = { "256", "512", "1K", "2K", "4K" };
				int                    idx = 0;
				for (int i = 0; i < 5; ++i) {
					if (Config::textureStream.minEdge >= kMins[i] * 0.75f) {
						idx = i;
					}
				}
				float v = static_cast<float>(idx);
				if (MenuApi::SliderFloat(T("Min. size##ts", "Min. Größe##ts"), &v, 0.0f, 4.0f, names[idx])) {
					Config::textureStream.minEdge = kMins[std::clamp(static_cast<int>(std::lround(v)), 0, 4)];
					Config::MarkDirty();
				}
				Tip(T("Textures are never shrunk below this edge length. Higher = safer, less saving.",
					"Texturen werden nie unter diese Kantenlänge verkleinert. Höher = sicherer, weniger Ersparnis."));
			}
			MenuApi::SeparatorText(T("Characters", "Figuren"));
			Toggle(T("Also clothing and armor of characters (optional)##ts", "Auch Kleidung und Rüstung von Figuren (optional)##ts"), Config::textureStream.streamClothing,
				T("Clothing and armor worn by NPCs far away are shrunk as well. Distance is taken from the character itself, so sitting or animated NPCs are measured correctly. Off by default. With some armor and clothing mods textures can turn black, purple or blurry until you come close. Whether it works depends on your installed mods, so if it looks wrong, turn this off.",
					"Kleidung und Rüstung weit entfernter NPCs werden ebenfalls verkleinert. Der Abstand wird an der Figur selbst gemessen, damit auch sitzende oder animierte NPCs richtig erfasst werden. Standard AUS. Bei manchen Rüstungs- und Kleidungsmods können Texturen schwarz, lila oder unscharf werden, bis man näher kommt. Ob es funktioniert, hängt von den installierten Mods ab. Sieht es falsch aus, bitte ausschalten."));
			Toggle(T("Also bodies, faces and hair (optional)##ts", "Auch Körper, Gesichter und Haare (optional)##ts"), Config::textureStream.streamCharacters,
				T("Body, face and hair textures (textures/actors/character) of far characters are shrunk as well. Whether it works depends on your installed body, face and hair mods. If faces or hair look wrong (black, purple, blurry), turn this off.",
					"Körper-, Gesichts- und Haartexturen (textures/actors/character) ferner Figuren werden ebenfalls verkleinert. Ob es funktioniert, hängt von den installierten Körper-, Gesichts- und Haarmods ab. Sehen Gesichter oder Haare falsch aus (schwarz, lila, unscharf), bitte ausschalten."));

			// eigener Block: gilt unabhaengig vom Modus und von der Entfernung (Review 1.0.69)
			MenuApi::SeparatorText(T("Upper limit (always applies)", "Obergrenze (gilt immer)"));
			{
				// Obergrenze: 1K / 2K / 4K / 8K / keine (Regler ueber den Index, Anzeige als Text)
				// 256 und 512 seit 1.0.76 (Wunsch auf Nexus: schwache Grafikkarten / Steam Deck)
				static constexpr float kCaps[] = { 256.0f, 512.0f, 1024.0f, 2048.0f, 4096.0f, 8192.0f, 0.0f };
				constexpr int          kUnlimited = 6;
				const char*            names[] = { "256", "512", "1K", "2K", "4K", "8K", T("unlimited", "unbegrenzt") };
				int                    idx = kUnlimited;
				for (int i = 0; i < kUnlimited; ++i) {
					if (Config::textureStream.maxEdge == kCaps[i]) {
						idx = i;
					}
				}
				float v = static_cast<float>(idx);
				if (MenuApi::SliderFloat(T("Max. texture size##ts", "Max. Texturgröße##ts"), &v, 0.0f, static_cast<float>(kUnlimited), names[idx])) {
					Config::textureStream.maxEdge = kCaps[std::clamp(static_cast<int>(std::lround(v)), 0, kUnlimited)];
					Config::MarkDirty();
				}
				Tip(T("Upper limit for all streamed textures, near ones too, independent of VRAM usage. Applied right away and when textures load. Excluded paths and the character switches above still apply.",
					"Obergrenze für alle gestreamten Texturen, auch nahe, unabhängig von der VRAM-Belegung. Wirkt sofort und beim Laden. Ausgenommene Pfade und die Figuren-Schalter oben gelten weiter."));
			}


			MenuApi::SeparatorText(T("Advanced: also include excluded types", "Erweitert: ausgenommene Arten mit einbeziehen"));
			MenuApi::TextWrapped("%s", T("These texture types are normally never downscaled, for good reasons: book text can become hard to read, distant mountains and terrain coarser. Tick a type if it looks fine for you. Untick and they go back to full size. Saved.",
											"Diese Texturarten werden normalerweise nie verkleinert, aus gutem Grund: Schrift in Büchern kann schwer lesbar werden, ferne Berge und Landschaft gröber. Häkchen setzen, wenn es bei dir gut aussieht. Häkchen weg, dann kommen sie wieder in voller Größe. Wird gespeichert."));
			DebugInclude(T("Distant terrain and LOD##ts", "Ferne Landschaft und LOD##ts"), TextureStream::kIncludeLod,
				T("Paths with \\lod\\ or terrain\\. Distant ground, mountains and simplified objects far away.",
					"Pfade mit \\lod\\ oder terrain\\. Ferner Boden, Berge und vereinfachte Objekte in der Ferne."));
			DebugInclude(T("Effects##ts", "Effekte##ts"), TextureStream::kIncludeEffects,
				T("textures\\effects\\. Fire, magic, glow, smoke. Effects drawn with the effect shader are not covered at all.",
					"textures\\effects\\. Feuer, Magie, Leuchten, Rauch. Effekte mit eigenem Effekt-Shader werden gar nicht erfasst."));
			DebugInclude(T("Books##ts", "Bücher##ts"), TextureStream::kIncludeBooks,
				T("Every path containing 'book', also bookshelves. Excluded so text stays readable.",
					"Alle Pfade mit 'book', auch Bücherregale. Ausgenommen, damit Schrift lesbar bleibt."));
			DebugInclude(T("Sky##ts", "Himmel##ts"), TextureStream::kIncludeSky,
				T("Paths with \\sky\\. Clouds, moons, stars - most use their own shader and are not covered.",
					"Pfade mit \\sky\\. Wolken, Monde, Sterne - die meisten haben einen eigenen Shader und werden nicht erfasst."));
			DebugInclude(T("Reflections (cubemaps)##ts", "Reflexionen (Cubemaps)##ts"), TextureStream::kIncludeCubemaps,
				T("cubemaps\\. Real cube maps can never be downscaled, only flat textures in this folder.",
					"cubemaps\\. Echte Würfelkarten lassen sich nie verkleinern, nur flache Texturen in diesem Ordner."));
			MenuApi::TextWrapped("%s", T("Not possible at all: grass, water and effect shader textures (other shaders), textures without mipmaps.",
											"Gar nicht möglich: Gras, Wasser und Effekt-Shader-Texturen (andere Shader), Texturen ohne Mipmaps."));
		}

		void __stdcall RenderScene()
		{
			RenderLightsAndPruning();

			MenuApi::SeparatorText(T("Skylighting culling (Community Shaders)", "Himmelslicht: kleine Objekte weglassen (Community Shaders)"));
			Toggle(T("Enabled##sky", "Aktiv##sky"), Config::skylightingCulling.enabled,
				T("Small objects are left out of the skylighting occlusion map.", "Kleine Objekte werden in der Himmelslicht-Karte weggelassen."));
			Slider(T("Min. object radius##sky", "Min. Objektradius##sky"), Config::skylightingCulling.minRadius, 32.0f, 512.0f, "%.0f",
				T("Objects smaller than this are left out.", "Kleinere Objekte werden weggelassen."));

			OcclusionSettings();

			MenuApi::SeparatorText(T("Decal culling", "Ferne Bodendetails weglassen"));
			Toggle(T("Enabled##decal", "Aktiv##decal"), Config::decalCulling.enabled,
				T("Small decals far away are not drawn.", "Kleine Bodendetails in der Ferne werden nicht gezeichnet."));
			Slider(T("From distance##decal", "Ab Entfernung##decal"), Config::decalCulling.maxDistance, 500.0f, 5000.0f, "%.0f",
				T("Decals farther away than this are not drawn. Below 1500 leaves can disappear.",
					"Weiter entfernte Decals werden nicht gezeichnet. Unter 1500 können Blätter auf dem Boden verschwinden."));
			Slider(T("Max. decal radius##decal", "Max. Radius##decal"), Config::decalCulling.maxRadius, 10.0f, 500.0f, "%.0f",
				T("Only decals smaller than this are affected. Footprints are about 22. From about 50 plaster and stone patches on walls disappear too (visible).",
					"Nur kleinere Bodendetails sind betroffen. Fußabdrücke haben etwa 22. Ab etwa 50 verschwinden auch Putz- und Steinflecken an Mauern (sichtbar)."));
		}
		// Hilfe: Bildfehler -> welcher Schalter
		void HelpEntry(const char* a_symptom, const char* a_switch)
		{
			MenuApi::BulletText("%s", a_symptom);
			MenuApi::TextWrapped("      -> %s", a_switch);
		}

		void __stdcall RenderHelp()
		{
			MenuApi::TextWrapped("%s", T("Something looks wrong? First press the hotkey (Page Up by default) to switch all optimizations off. If the issue stays, it does not come from SPS. If it goes away, switch on again and turn off the switch listed below for your issue.",
											"Sieht etwas falsch aus? Zuerst mit der Taste (Standard Bild auf) alle Optimierungen ausschalten. Bleibt der Fehler, kommt er nicht von SPS. Verschwindet er, wieder einschalten und den unten genannten Schalter für den Fehler ausschalten."));

			MenuApi::SeparatorText(T("Shadows", "Schatten"));
			HelpEntry(T("Small objects in the distance have no sun shadow", "Kleine Objekte in der Ferne haben keinen Sonnenschatten"),
				T("Shadows > Sun shadow culling (or lower 'Min. apparent size')", "Schatten > Sonnenschatten kleiner Objekte weglassen (oder 'Min. scheinbare Größe' senken)"));
			HelpEntry(T("Objects near torches or fires are missing their shadow", "Objekten an Fackeln oder Feuern fehlt der Schatten"),
				T("Shadows > Torch / point light shadow culling (in interiors: 'Also in interiors')", "Schatten > Fackelschatten kleiner Objekte weglassen (in Innenräumen: 'Auch in Innenräumen')"));
			HelpEntry(T("Characters far away have no shadow", "Figuren in der Ferne haben keinen Schatten"),
				T("Shadows > Character shadow culling (or raise the distance)", "Schatten > Figurenschatten in der Ferne weglassen (oder Entfernung erhöhen)"));
			HelpEntry(T("A torch light briefly goes dark, or a shadow stays where a door or object used to be", "Ein Fackellicht wird kurz dunkel, oder ein Schatten bleibt, wo eine Tür oder ein Objekt war"),
				T("Shadows > Shadow cache for static lights", "Schatten > Schatten fester Lichter zwischenspeichern"));
			HelpEntry(T("Sun shadows or objects flicker", "Sonnenschatten oder Objekte flackern"),
				T("Shadows > Shadow instancing", "Schatten > Gleiche Schatten bündeln"));
			HelpEntry(T("Far shadows follow the sun in small steps", "Ferne Schatten folgen der Sonne in kleinen Schritten"),
				T("Overview > Far shadow cache", "Übersicht > Ferne Sonnenschatten zwischenspeichern"));

			MenuApi::SeparatorText(T("Textures", "Texturen"));
			HelpEntry(T("Textures are blurry up close or get sharp only after a moment", "Texturen sind aus der Nähe unscharf oder werden erst nach einem Moment scharf"),
				T("Texture streaming > Downscale distant textures (or raise 'Safety factor' / 'Min. size')", "Textur-Streaming > Ferne Texturen verkleinern (oder 'Sicherheitsfaktor' / 'Min. Größe' erhöhen)"));
			HelpEntry(T("Faces or hair look black, purple or blurry", "Gesichter oder Haare sehen schwarz, lila oder unscharf aus"),
				T("Texture streaming > Also bodies, faces and hair", "Textur-Streaming > Auch Körper, Gesichter und Haare"));
			if (TextureStream::OtherDownscalerLoaded()) {
				HelpEntry(T("Texture errors with Texture Downscaler installed", "Texturfehler mit installiertem Texture Downscaler"),
					T("Texture streaming > Downscale distant textures off (Texture Downscaler then handles VRAM alone)", "Textur-Streaming > Ferne Texturen verkleinern aus (Texture Downscaler regelt dann den VRAM allein)"));
			}
			HelpEntry(T("Clothing or armor of NPCs looks blurry", "Kleidung oder Rüstung von NPCs ist unscharf"),
				T("Texture streaming > Also clothing and armor of characters", "Textur-Streaming > Auch Kleidung und Rüstung von Figuren"));
			HelpEntry(T("Use 'Log textures under crosshair' to report a texture issue (writes path and size to SPS.log)", "Für Texturfehler 'Texturen unter dem Fadenkreuz protokollieren' nutzen (schreibt Pfad und Größe in SPS.log)"),
				T("Debug > Log textures under crosshair", "Debug > Texturen unter dem Fadenkreuz protokollieren"));

			MenuApi::SeparatorText(T("Scene", "Szene"));
			HelpEntry(T("Footprints, blood or leaves on the ground are missing in the distance", "Fußspuren, Blut oder Laub auf dem Boden fehlen in der Ferne"),
				T("Lights and scene > Decal culling", "Licht und Szene > Ferne Bodendetails weglassen"));
			HelpEntry(T("Rain or snow falls through small roofs, or small objects look wrong in skylighting (Community Shaders)", "Regen oder Schnee fällt durch kleine Dächer, oder kleine Objekte wirken im Himmelslicht falsch (Community Shaders)"),
				T("Lights and scene > Skylighting culling", "Licht und Szene > Himmelslicht: kleine Objekte weglassen"));
			HelpEntry(T("Characters walking past a torch are lit a moment late", "An einer Fackel vorbeilaufende Figuren werden einen Moment zu spät beleuchtet"),
				T("Lights and scene > Light assignment throttle (or lower 'Max. age')", "Licht und Szene > Licht-Zuordnung drosseln (oder 'Max. Alter' senken)"));
			HelpEntry(T("Whole objects disappear for a moment or pop in", "Ganze Objekte fehlen kurz oder ploppen auf"),
				T("Lights and scene > Hide occluded objects", "Licht und Szene > Verdeckte Objekte weglassen"));
			HelpEntry(T("Tiny far objects pop in", "Winzige ferne Objekte ploppen auf"),
				T("Overview > Optional: Main view micro culling (off by default)", "Übersicht > Optional: Winzige Objekte im Bild weglassen (standardmäßig aus)"));

			MenuApi::SeparatorText(T("Reporting a bug", "Fehler melden"));
			MenuApi::TextWrapped("%s", T("Please attach SPS.log (Documents\\My Games\\Skyrim Special Edition\\SKSE) and say where it happened and which switch makes it go away.",
											"Bitte SPS.log anhängen (Dokumente\\My Games\\Skyrim Special Edition\\SKSE) und sagen, wo es passiert ist und welcher Schalter es behebt."));
		}
	}

	bool IsGerman()
	{
		static const bool german = DetectGerman();
		return german;
	}

	void Register()
	{
		if (!MenuApi::IsInstalled()) {
			logger::warn("SKSE Menu Framework not installed - no menu, settings via INI only");
			return;
		}
		g_german = IsGerman();
#ifdef SPS_TEXTURES_ONLY
		// Textur-Build: nur Textur-Streaming (die uebrigen Seiten gehoeren zu nicht installierten Funktionen)
		const std::string section = "SPS Texture Streaming/";
		MenuApi::AddSectionItem(section + T("Texture streaming", "Textur-Streaming"), Tracked<RenderTextures>);
		MenuApi::AddSectionItem(section + "Debug", Tracked<RenderDebugTextures>);
		logger::info("Menu registered in SKSE Menu Framework (version {:.1f}, texture streaming only)", MenuApi::Version());
#else
		MenuApi::AddSectionItem(kSection + T("Overview", "Übersicht"), Tracked<RenderOverview>);
		MenuApi::AddSectionItem(kSection + T("Shadows", "Schatten"), Tracked<RenderShadows>);
		MenuApi::AddSectionItem(kSection + T("Texture streaming", "Textur-Streaming"), Tracked<RenderTextures>);
		MenuApi::AddSectionItem(kSection + T("Lights and scene", "Licht und Szene"), Tracked<RenderScene>);
		MenuApi::AddSectionItem(kSection + T("Help with visual issues", "Hilfe bei Bildfehlern"), Tracked<RenderHelp>);
		MenuApi::AddSectionItem(kSection + "Debug", Tracked<RenderDebug>);
		logger::info("Menu registered in SKSE Menu Framework (version {:.1f})", MenuApi::Version());
#endif
	}
}
