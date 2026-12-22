#include "TextureStream.h"
#include "VfuncHook.h"
#include "Features.h"

#include "Config.h"
#include "DetourHelper.h"
#include "GpuMemory.h"
#include "SceneUtil.h"
#include "RenderLock.h"

#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace TextureStream
{
	namespace
	{
		namespace W = REX::W32;
		using Clock = std::chrono::steady_clock;

		// ---------------- Formate / DDS ----------------

		struct FormatInfo
		{
			bool          bc = false;  // Blockkompression: bytes = Bytes je 4x4-Block, sonst Bytes je Pixel
			std::uint32_t bytes = 0;   // 0 = unbekannt (nie anfassen)
			std::uint32_t dxgi = 0;    // kanonische Formatfamilie; 0 = unbekannt

			bool operator==(const FormatInfo&) const = default;
		};

		// sRGB-/Typeless-Varianten teilen dasselbe Pixelformat. Signed/Unsigned-Formate bleiben getrennt.
		std::uint32_t FormatFamily(std::uint32_t a_dxgi) noexcept
		{
			switch (a_dxgi) {
			case 9: case 11: return 11;       // R16G16B16A16 typeless/UNORM
			case 23: case 24: return 24;      // R10G10B10A2 typeless/UNORM
			case 27: case 28: case 29: return 28;  // R8G8B8A8 typeless/UNORM/sRGB
			case 48: case 49: return 49;      // R8G8 typeless/UNORM
			case 53: case 56: return 56;      // R16 typeless/UNORM (D16_UNORM=55 bleibt getrennt)
			case 60: case 61: return 61;      // R8 typeless/UNORM
			case 70: case 71: case 72: return 71;  // BC1
			case 73: case 74: case 75: return 74;  // BC2
			case 76: case 77: case 78: return 77;  // BC3
			case 79: case 80: return 80;      // BC4 UNORM
			case 82: case 83: return 83;      // BC5 UNORM
			case 94: case 95: return 95;      // BC6H UF16
			case 97: case 98: case 99: return 98;  // BC7
			case 87: case 90: case 91: return 87;  // B8G8R8A8
			case 88: case 92: case 93: return 88;  // B8G8R8X8
			default: return a_dxgi;
			}
		}

		FormatInfo InfoOf(std::uint32_t a_dxgi) noexcept
		{
			switch (a_dxgi) {
			case 70: case 71: case 72:  // BC1
			case 79: case 80: case 81:  // BC4
				return { true, 8, FormatFamily(a_dxgi) };
			case 73: case 74: case 75:  // BC2
			case 76: case 77: case 78:  // BC3
			case 82: case 83: case 84:  // BC5
			case 94: case 95: case 96:  // BC6H
			case 97: case 98: case 99:  // BC7
				return { true, 16, FormatFamily(a_dxgi) };
			case 23: case 24: case 25:                                // R10G10B10A2
			case 27: case 28: case 29: case 30: case 31: case 32:     // R8G8B8A8
			case 87: case 88: case 90: case 91: case 92: case 93:     // B8G8R8A8 / X8
				return { false, 4, FormatFamily(a_dxgi) };
			case 9: case 10: case 11: case 12: case 13: case 14:  // R16G16B16A16
				return { false, 8, FormatFamily(a_dxgi) };
			case 48: case 49: case 50: case 51: case 52:              // R8G8
			case 53: case 54: case 55: case 56: case 57: case 58: case 59:  // R16 / D16
			case 85: case 86: case 115:                               // B5G6R5 / B5G5R5A1 / B4G4R4A4
				return { false, 2, FormatFamily(a_dxgi) };
			case 60: case 61: case 62: case 63: case 64: case 65:  // R8 / A8
				return { false, 1, FormatFamily(a_dxgi) };
			default:
				return {};
			}
		}

		std::uint64_t MipBytes(FormatInfo a_fi, std::uint32_t a_w, std::uint32_t a_h) noexcept
		{
			if (a_fi.bc) {
				return std::uint64_t(std::max(1u, (a_w + 3) / 4)) * std::max(1u, (a_h + 3) / 4) * a_fi.bytes;
			}
			return std::uint64_t(a_w) * a_h * a_fi.bytes;
		}

		std::uint32_t RowPitch(FormatInfo a_fi, std::uint32_t a_w) noexcept
		{
			return a_fi.bc ? std::max(1u, (a_w + 3) / 4) * a_fi.bytes : a_w * a_fi.bytes;
		}

		// Speicher aller Mip-Stufen ab Groesse w x h
		std::uint64_t ChainBytes(FormatInfo a_fi, std::uint32_t a_w, std::uint32_t a_h, std::uint32_t a_mips) noexcept
		{
			std::uint64_t sum = 0;
			for (std::uint32_t i = 0; i < a_mips; ++i) {
				sum += MipBytes(a_fi, std::max(1u, a_w >> i), std::max(1u, a_h >> i));
			}
			return sum;
		}

		constexpr std::uint32_t FourCC(char a, char b, char c, char d) { return std::uint32_t(std::uint8_t(a)) | (std::uint32_t(std::uint8_t(b)) << 8) | (std::uint32_t(std::uint8_t(c)) << 16) | (std::uint32_t(std::uint8_t(d)) << 24); }

		struct DDSPixelFormat
		{
			std::uint32_t size, flags, fourCC, rgbBitCount, rMask, gMask, bMask, aMask;
		};
		struct DDSHeader
		{
			std::uint32_t  size, flags, height, width, pitch, depth, mipCount;
			std::uint32_t  reserved1[11];
			DDSPixelFormat pf;
			std::uint32_t  caps, caps2, caps3, caps4, reserved2;
		};
		static_assert(sizeof(DDSHeader) == 124);
		struct DDSHeaderDX10
		{
			std::uint32_t dxgiFormat, resourceDimension, miscFlag, arraySize, miscFlags2;
		};

		// Legacy-DDS hat kein DXGI-Feld. Nur eindeutig erkennbare Formate übernehmen;
		// unbekannte Masken bleiben 0 und werden nicht zum Neuladen verwendet.
		std::uint32_t LegacyFormat(const DDSPixelFormat& a_pf) noexcept
		{
			if (a_pf.rgbBitCount == 32) {
				if (a_pf.rMask == 0x000000FF && a_pf.gMask == 0x0000FF00 && a_pf.bMask == 0x00FF0000 && a_pf.aMask == 0xFF000000) {
					return 28;  // R8G8B8A8
				}
				if (a_pf.rMask == 0x00FF0000 && a_pf.gMask == 0x0000FF00 && a_pf.bMask == 0x000000FF) {
					return a_pf.aMask == 0xFF000000 ? 87 : (a_pf.aMask == 0 ? 88 : 0);  // B8G8R8A8/X8
				}
			}
			if (a_pf.rgbBitCount == 24 && a_pf.rMask == 0x00FF0000 && a_pf.gMask == 0x0000FF00 && a_pf.bMask == 0x000000FF) {
				return 88;  // B8G8R8X8
			}
			if (a_pf.rgbBitCount == 16) {
				if (a_pf.rMask == 0xFFFF && a_pf.gMask == 0 && a_pf.bMask == 0) {
					return 56;  // R16 UNORM
				}
				if (a_pf.rMask == 0xF800 && a_pf.gMask == 0x07E0 && a_pf.bMask == 0x001F) {
					return 85;  // B5G6R5
				}
				if (a_pf.rMask == 0x7C00 && a_pf.gMask == 0x03E0 && a_pf.bMask == 0x001F && a_pf.aMask == 0x8000) {
					return 86;  // B5G5R5A1
				}
				if (a_pf.rMask == 0x0F00 && a_pf.gMask == 0x00F0 && a_pf.bMask == 0x000F && a_pf.aMask == 0xF000) {
					return 115;  // B4G4R4A4
				}
			}
			if (a_pf.rgbBitCount == 8) {
				if (a_pf.rMask == 0xFF && a_pf.aMask == 0) {
					return 61;  // R8 UNORM
				}
				if (a_pf.aMask == 0xFF && a_pf.rMask == 0) {
					return 65;  // A8
				}
			}
			return 0;
		}

		struct FileInfo
		{
			std::uint32_t width = 0, height = 0, mips = 0;
			FormatInfo    fi;
			std::uint32_t dataOffset = 0;  // Beginn der Pixeldaten
		};

		// Oeffnet die Datei (lose oder aus BSA) und liest den Kopf. Leerer Fehlertext = ok.
		std::string ReadHeader(RE::BSResourceNiBinaryStream& a_stream, FileInfo& a_out)
		{
			if (!a_stream.good()) {
				return "file not found";
			}
			std::uint32_t magic = 0;
			DDSHeader     h{};
			if (!a_stream.read(&magic, 1) || magic != FourCC('D', 'D', 'S', ' ') || !a_stream.read(&h, 1) || h.size != 124) {
				return "not a DDS";
			}
			a_out.width = h.width;
			a_out.height = h.height;
			a_out.mips = std::max(1u, h.mipCount);
			a_out.dataOffset = 4 + 124;
			if (h.caps2 & 0x200) {
				return "Cubemap";
			}
			if (h.depth > 1 && (h.caps2 & 0x200000)) {
				return "volume texture";
			}
			const auto& pf = h.pf;
			if (pf.flags & 0x4) {  // FourCC
				switch (pf.fourCC) {
				case FourCC('D', 'X', 'T', '1'):
					a_out.fi = { true, 8, 71 };
					break;
				case FourCC('A', 'T', 'I', '1'):
				case FourCC('B', 'C', '4', 'U'):
					a_out.fi = { true, 8, 80 };
					break;
				case FourCC('B', 'C', '4', 'S'):
					a_out.fi = { true, 8, 81 };
					break;
				case FourCC('D', 'X', 'T', '2'):
				case FourCC('D', 'X', 'T', '3'):
					a_out.fi = { true, 16, 74 };
					break;
				case FourCC('D', 'X', 'T', '4'):
				case FourCC('D', 'X', 'T', '5'):
					a_out.fi = { true, 16, 77 };
					break;
				case FourCC('A', 'T', 'I', '2'):
				case FourCC('B', 'C', '5', 'U'):
					a_out.fi = { true, 16, 83 };
					break;
				case FourCC('B', 'C', '5', 'S'):
					a_out.fi = { true, 16, 84 };
					break;
				case FourCC('D', 'X', '1', '0'):
					{
						DDSHeaderDX10 dx{};
						if (!a_stream.read(&dx, 1)) {
							return "DX10 header missing";
						}
						a_out.dataOffset += sizeof(DDSHeaderDX10);
						if (dx.resourceDimension != 3 || dx.arraySize > 1 || (dx.miscFlag & 0x4)) {
							return "not a simple 2D image";
						}
						a_out.fi = InfoOf(dx.dxgiFormat);
						break;
					}
				default:
					return std::format("FourCC 0x{:08X} unknown", pf.fourCC);
				}
			} else if (pf.flags & (0x40 | 0x20000 | 0x2)) {  // RGB / Luminanz / Alpha
				const auto legacy = LegacyFormat(pf);
				if (!legacy) {
					return "pixel format unknown";
				}
				a_out.fi = { false, pf.rgbBitCount / 8, legacy };
			} else {
				return "pixel format unknown";
			}
			if (a_out.fi.bytes == 0) {
				return "format not supported";
			}
			return {};
		}

		// ---------------- Zustand je Textur (nur Main-Thread) ----------------

		enum class Probe : std::uint8_t
		{
			kNone,
			kPending,
			kOk,
			kBad
		};

		// Obergrenze aus dem Menue (Kantenlaenge, 0 = keine) - je Frame gesetzt, nur bei aktivem Streaming (Main-Thread)
		std::uint32_t g_userCap = 0;
		// Kopie fuer die Lade-Threads
		std::atomic<std::uint32_t> g_userCapLoad{ 0 };

		struct TexState
		{
			RE::NiPointer<RE::NiSourceTexture> hold;  // haelt die Textur am Leben, solange wir sie veraendert haben / bearbeiten
			W::ID3D11Resource*                 res = nullptr;  // aktuelles D3D-Objekt (anderes = Spiel hat neu geladen)
			std::string                        path;           // BSResource-Pfad ("textures\...")
			const char*                        name = nullptr;  // Dateiname-Zeiger (BSFixedString, gepoolt) zum Erkennen wiederverwendeter Adressen
			std::uint32_t                      fullW = 0, fullH = 0, fullMips = 0;  // Original (laut Datei)
			std::uint32_t                      curW = 0, curH = 0, curMips = 0;     // jetzt im VRAM
			std::uint32_t                      format = 0;
			FormatInfo                         fi;
			Probe                              probe = Probe::kNone;
			bool                               eligible = false;
			bool                               eligibleBase = false;  // ohne Ausschlussliste (Debug-Schalter koennen sie aendern)
			bool                               busy = false;  // Auftrag laeuft
			std::uint32_t                      passId = 0;    // zuletzt gesehen in Durchlauf
			std::uint32_t                      skinPass = 0;  // zuletzt an einer Figur (geskinnt) gesehen - bleibt immer voll
			float                              passNeed = 0;  // max. Bildschirmgroesse (px) im Durchlauf
			std::uint32_t                      lowPasses = 0;
			std::uint32_t                      lowTarget = 0;
			Clock::time_point                  lastSeen{};
			Clock::time_point                  lastReload{};  // zuletzt groesser geladen (Abkuehlzeit gegen Hin und Her)
			// Kleiner als die Datei geladen, aber nicht von uns (Texture Downscaler, Texturqualitaet des Spiels): diese Groesse
			// ist die Obergrenze - bis 1.0.45 wurde auf Dateigroesse nachgeladen, auch bei ausgeschaltetem Streaming
			std::uint32_t                      extCap = 0;
			bool                               ours = false;  // die aktuelle Verkleinerung stammt von uns
			std::uint8_t                       fails = 0;      // fehlgeschlagene Neuladungen in Folge
			bool                               isCharacter = false;           // Pfad unter actors\character\ (einmal bestimmt)
			std::uint32_t                      remembered = 0xFFFFFFFFu;      // zuletzt an RememberEdge gemeldet (nur Aenderungen melden)
			Clock::time_point                  retryAfter{};   // nach Fehler erst danach wieder versuchen

			std::uint32_t FullEdge() const noexcept { return std::max(fullW, fullH); }
			std::uint32_t CurEdge() const noexcept { return std::max(curW, curH); }
			// groesste erlaubte Kante: Datei, fremde Obergrenze, Obergrenze aus dem Menue
			std::uint32_t LimitEdge() const noexcept
			{
				auto m = FullEdge();
				if (extCap) {
					m = std::min(m, extCap);
				}
				if (g_userCap) {
					m = std::min(m, g_userCap);
				}
				return m;
			}
			bool Reduced() const noexcept { return CurEdge() < LimitEdge(); }
			// durch die Obergrenze aus dem Menue kleiner als Datei / fremde Obergrenze (im Bericht getrennt gezaehlt)
			bool CapReduced() const noexcept { return g_userCap && !Reduced() && CurEdge() < (extCap ? std::min(FullEdge(), extCap) : FullEdge()); }
		};

		std::unordered_map<RE::BSGraphics::Texture*, TexState> g_tex;
		// Schuetzt g_tex und den ganzen Main-Thread-Zustand: ApplyResults/PreviewTick laufen als SKSE-Task auf einem
		// anderen Thread als OnFrame (PlayerCharacter::Update), Reset kommt aus Event-Sinks. Gleichzeitige Zugriffe
		// beschaedigten die Tabelle -> Spiel hing nach dem Ladebildschirm (Rifton, 1.0.4). Rekursiv: OnFrame ruft
		// ApplyResults selbst auf. Der Worker- und die Lade-Threads nehmen diese Sperre nie.
		std::recursive_mutex g_stateLock;

		W::ID3D11Device*        g_device = nullptr;
		W::ID3D11DeviceContext* g_context = nullptr;

		// ---------------- VRAM-Belegung (Budget-Modus) ----------------
		W::IDXGIAdapter3*          g_adapter = nullptr;
		std::atomic<std::uint64_t> g_vramUsage{ 0 }, g_vramBudget{ 0 };
		std::atomic<float>         g_vramPct{ -1.0f };  // -1 = unbekannt
		std::uint32_t              g_reducedCount = 0;   // verkleinerte Texturen (Stand letzter Durchlauf)
		// Windows-Zaehler fuer den ganzen Prozess (Hintergrund-Thread, 1x/s): enthaelt auch CS/DLSS/FG-Speicher
		std::atomic<std::uint64_t> g_procDedicated{ 0 }, g_procShared{ 0 };
		std::atomic<std::uint64_t> g_dxgiUsage{ 0 };
		// so viel ausgelagert = VRAM laeuft ueber. 0.22.10: eigenes Neuladen erzeugt kurz ~150-200 MB (Upload-Puffer)
		// -> bei 128 MB loeste das Auffuellen selbst Knappheit aus und verkleinerte gleich wieder (Hin und Her)
		constexpr std::uint64_t    kSharedPressure = 256ull << 20;
		// Ausgelagerter Speicher bleibt oft minutenlang stehen, auch wenn laengst wieder Platz ist (1.0.47: Auffuellen nie,
		// VRAM blieb bei 77 %) -> zaehlt nur, solange er waechst
		std::atomic<Clock::rep>    g_sharedRiseTicks{ 0 };
		// Gerade verkleinert, in der VRAM-Anzeige aber noch nicht frei (Freigabe verzoegert): als frei mitrechnen, sonst wird
		// weiter verkleinert (1.0.47: 4,5 GB statt ~1 GB beim Betreten der Stadt)
		std::atomic<std::uint64_t> g_recentFreedBytes{ 0 };
		std::deque<std::pair<Clock::time_point, std::uint64_t>> g_recentFreed;  // Main-Thread

		bool SharedRising(Clock::duration a_within) noexcept
		{
			const auto t = g_sharedRiseTicks.load(std::memory_order_relaxed);
			return t != 0 && Clock::now().time_since_epoch().count() - t < a_within.count();
		}
		// Auffuellen erst nach ruhiger Phase: direkt nach dem Laden ist der VRAM kurz leer, waehrend die Szene noch
		// hereinkommt -> 0.20.4 fuellte 4 GB auf und verkleinerte gleich wieder (Hin und Her)
		Clock::time_point          g_lastPressure{};
		Clock::time_point          g_lastLoad{};
		constexpr auto             kRefillCalm = 30s;
		// Kopien fuer die Lade-Threads (Stufe 3)
		std::atomic<Clock::rep>    g_lastPressureTicks{ 0 }, g_lastLoadTicks{ 0 };
		// Waehrend eines Ladebildschirms ist der VRAM kurz leer -> ohne das lud Stufe 3 alles voll, danach 97 % und
		// Massen-Verkleinern mit Rucklern (langer Test 0.22.10). War kurz vorher Knappheit, gilt sie beim Laden weiter.
		constexpr auto             kLoadWindow = 60s;
		constexpr auto             kPressureMemory = 10min;
		// Auffuellen: noch nicht eingetroffene Neuladungen mitzaehlen, sonst stapeln mehrere Durchlaeufe (je 0,5 s)
		// Auftraege fuer denselben freien Platz (langer Test: bis 3,6 GB in 10 s, VRAM 89 %, danach Verkleinern)
		std::uint64_t              g_inflightUp = 0;  // Main-Thread
		std::deque<std::pair<Clock::time_point, std::uint64_t>> g_upSettle;  // fertig, aber noch nicht in der VRAM-Anzeige (Main-Thread)
		Clock::time_point          g_lastRefill{};    // zuletzt aufgefuellt (eigener Anstieg - zaehlt nicht als Sprung)
		constexpr std::uint64_t    kRefillPerPass = 512ull << 20;

		void InitAdapter()
		{
			W::IDXGIDevice* dxgiDevice = nullptr;
			if (g_device->QueryInterface(W::IID_IDXGIDevice, reinterpret_cast<void**>(&dxgiDevice)) < 0 || !dxgiDevice) {
				logger::warn("TextureStream: no IDXGIDevice - budget mode not possible, always downscaling");
				return;
			}
			W::IDXGIAdapter* adapter = nullptr;
			if (dxgiDevice->GetAdapter(&adapter) >= 0 && adapter) {
				adapter->QueryInterface(W::IID_IDXGIAdapter3, reinterpret_cast<void**>(&g_adapter));
				adapter->Release();
			}
			dxgiDevice->Release();
			if (!g_adapter) {
				logger::warn("TextureStream: no IDXGIAdapter3 - budget mode not possible, always downscaling");
			}
		}

		void UpdateVram()
		{
			if (!g_adapter) {
				return;
			}
			W::DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (g_adapter->QueryVideoMemoryInfo(0, W::DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info) >= 0 && info.budget > 0) {
				// DXGI sieht nur einen Teil (0.20.3: 1,5-2,5 GB zu wenig) -> der groessere Wert zaehlt
				const auto usage = std::max(info.currentUsage, g_procDedicated.load(std::memory_order_relaxed));
				g_dxgiUsage.store(info.currentUsage, std::memory_order_relaxed);
				g_vramUsage.store(usage, std::memory_order_relaxed);
				g_vramBudget.store(info.budget, std::memory_order_relaxed);
				g_vramPct.store(100.0f * static_cast<float>(usage) / static_cast<float>(info.budget), std::memory_order_relaxed);
			}
		}

		// Aus Lade-Threads: Belegung hoechstens alle 100 ms selbst abfragen (im Ladebildschirm laeuft OnFrame nicht)
		std::atomic<std::int64_t> g_lastVramQuery{ 0 };

		void RefreshVramThrottled()
		{
			const auto now = Clock::now().time_since_epoch().count();
			auto       last = g_lastVramQuery.load(std::memory_order_relaxed);
			if (now - last >= std::chrono::duration_cast<Clock::duration>(100ms).count() && g_lastVramQuery.compare_exchange_strong(last, now)) {
				UpdateVram();
			}
		}

		// Freier VRAM im Windows-Budget (MB), -1 = unbekannt
		double FreeMB() noexcept
		{
			const auto budget = g_vramBudget.load(std::memory_order_relaxed), usage = g_vramUsage.load(std::memory_order_relaxed);
			if (budget == 0) {
				return -1.0;
			}
			return (static_cast<double>(budget) - static_cast<double>(usage) + static_cast<double>(g_recentFreedBytes.load(std::memory_order_relaxed))) / 1048576.0;
		}

		// Freier VRAM ohne "gerade freigegeben" (MB, -1 = unbekannt): fuer Neuladen. Der verzoegert freigegebene Speicher ist
		// noch belegt - zaehlte er beim Neuladen als frei, fuellte sich das VRAM mit Neuladungen, waehrend gleichzeitig
		// verkleinert wurde (Test 13.10.: 388 verkleinert, 903 neu geladen in einer Minute, 805 MB ausgelagert)
		double FreeMBForReload() noexcept
		{
			const auto budget = g_vramBudget.load(std::memory_order_relaxed), usage = g_vramUsage.load(std::memory_order_relaxed);
			return budget == 0 ? -1.0 : (static_cast<double>(budget) - static_cast<double>(usage)) / 1048576.0;
		}

		// Darf verkleinert werden? Im Budget-Modus nur, wenn weniger als der Puffer frei ist (unbekannt = ja)
		bool Pressure() noexcept
		{
			const auto& cfg = Config::textureStream;
			if (!cfg.budgetMode) {
				return true;
			}
			const double free = FreeMB();
			// Ausgelagerter Speicher = der VRAM laeuft schon ueber (genau das verursachte die Ruckler beim Umdrehen)
			// Nur solange der VRAM auch nahe der Schwelle ist - Windows holt Ausgelagertes nicht immer sofort zurueck,
			// sonst wuerde endlos weiter verkleinert
			const bool overflowing = g_procShared.load(std::memory_order_relaxed) >= kSharedPressure && SharedRising(10s) && free <= cfg.reserveMB + cfg.refillGapMB / 2.0;
			return free < 0.0 || free <= cfg.reserveMB || overflowing;
		}

		// Alte Prozent-Werte (bis 1.0.46) in MB umrechnen, sobald das Budget bekannt ist - gleiche Schwelle wie vorher
		void MigrateLegacyThresholds() noexcept
		{
			auto&      cfg = Config::textureStream;
			const auto budget = g_vramBudget.load(std::memory_order_relaxed);
			if ((cfg.legacyStartPct < 0.0f && cfg.legacyGapPct < 0.0f) || budget == 0) {
				return;
			}
			const double mb = static_cast<double>(budget) / 1048576.0;
			const auto   round64 = [](double a_v) { return static_cast<float>(std::round(a_v / 64.0) * 64.0); };
			if (cfg.legacyStartPct >= 0.0f) {
				cfg.reserveMB = std::clamp(static_cast<float>(std::round(mb * (100.0 - cfg.legacyStartPct) / 100.0 / 256.0) * 256.0), 256.0f, 6144.0f);
			}
			if (cfg.legacyGapPct >= 0.0f) {
				cfg.refillGapMB = std::clamp(round64(mb * cfg.legacyGapPct / 100.0), 256.0f, 4096.0f);
			}
			logger::info("TextureStream: VRAM threshold from percent ({:.0f} %, gap {:.0f} %) converted to keep {:.0f} MB free, refill gap {:.0f} MB",
				cfg.legacyStartPct, cfg.legacyGapPct, cfg.reserveMB, cfg.refillGapMB);
			cfg.legacyStartPct = cfg.legacyGapPct = -1.0f;
			Config::MarkDirty();
		}

		bool LoadPressure() noexcept
		{
			if (Pressure()) {
				return true;
			}
			const auto now = Clock::now().time_since_epoch().count();
			const auto load = g_lastLoadTicks.load(std::memory_order_relaxed), pressure = g_lastPressureTicks.load(std::memory_order_relaxed);
			return load != 0 && pressure != 0 && now - load < Clock::duration(kLoadWindow).count() &&
			       now - pressure < Clock::duration(kPressureMemory).count();
		}

		// Gegen Hin und Her (Plattenlast): groesser laden erst bei deutlich mehr Bedarf, verkleinern erst nach
		// Abkuehlzeit seit dem letzten Neuladen und nach mehreren Durchlaeufen mit geringem Bedarf
		constexpr float kUpMargin = 1.25f;
		// Bei Knappheit (0.21.1 am Markt: 95-98 % VRAM, ~1000 Neuladungen/min): groesser nur, wenn deutlich zu klein,
		// und ohne Reserve-Stufe (die verdoppelt die Kante = 4x Speicher)
		constexpr float kUpMarginPressure = 2.0f;

		float UpMargin() noexcept;
		std::uint32_t UpTarget(std::uint32_t a_want, std::uint32_t a_full) noexcept;
		constexpr auto  kCooldown = 30s;
		constexpr int   kLowPasses = 3;

		float UpMargin() noexcept
		{
			return Pressure() ? kUpMarginPressure : kUpMargin;
		}

		std::uint32_t UpTarget(std::uint32_t a_want, std::uint32_t a_full) noexcept
		{
			return Pressure() ? std::min(a_full, a_want) : std::min(a_full, a_want * 2);
		}

		// ---------------- Statistik ----------------
		struct Counters
		{
			std::uint32_t downs = 0, ups = 0, upFails = 0, upExpired = 0, probesBad = 0;
			std::uint32_t renderLockBusy = 0;  // Frames, in denen die Render-Sperre belegt war (Einsetzen/Verkleinern verschoben)
			std::uint32_t downsSkipped = 0;  // Verkleinern verworfen: veraltet oder inzwischen gebraucht
			std::uint32_t recognized = 0;    // von uns verkleinert, nach Reset/Vergessen am Kennzeichen wiedererkannt
			std::uint32_t pingPong = 0;
			std::uint32_t refills = 0;  // zum Auffuellen wieder voll geladen  // verkleinert, obwohl erst vor < 60 s neu geladen
			double        upMs = 0, upMB = 0;
			std::uint32_t passes = 0, passFrames = 0, passNodes = 0;
			double        passMs = 0;
			double        passEndMs = 0, passEndMaxMs = 0;  // Abschluss je Durchlauf (PassEnd)
		} g_stats;
		std::uint32_t g_failLogged = 0;

		// ---------------- verzoegerte Freigabe (Render-Jobs koennten den alten Zeiger noch halten) ----------------
		// Grosse Texturen gebuendelt freizugeben liess den Treiber haengen (0.18.3: 180-255-ms-Frames bei Wellen von
		// >1000 Verkleinerungen) -> hoechstens kReleaseBytesPerCall pro Aufruf, aelteste zuerst.
		struct Deferred
		{
			Clock::time_point time;
			W::IUnknown*      obj;
			std::uint64_t     bytes;
		};
		std::deque<Deferred>    g_deferred;
		// 1.0.13: zweimal fiel die Freigabe einer 43-MB-Textur mit einem 200-250-ms-Frame zusammen -> kleinere Portionen
		constexpr std::uint64_t kReleaseBytesPerCall = 32ull << 20;
		// Neu geladene Texturen: hoechstens so viel pro Frame einsetzen (mind. eine)
		constexpr double        kSwapMBPerFrame = 48.0;
		Clock::time_point       g_swapWindow{};
		double                  g_swapMB = 0;

		// Ruckler-Protokoll (unter g_stateLock)
		FrameActivity g_act;

		void DeferRelease(W::IUnknown* a_obj, std::uint64_t a_bytes = 0)
		{
			if (a_obj) {
				g_deferred.push_back({ Clock::now(), a_obj, a_bytes });
			}
		}

		void ProcessDeferred()
		{
			const auto    now = Clock::now();
			std::uint64_t released = 0;
			while (!g_deferred.empty() && now - g_deferred.front().time >= 500ms) {
				const auto& e = g_deferred.front();
				if (released > 0 && released + e.bytes > kReleaseBytesPerCall) {
					break;
				}
				released += e.bytes;
				if (e.bytes) {
					++g_act.released;
					g_act.releasedMB += e.bytes / 1048576.0;
				}
				e.obj->Release();
				g_deferred.pop_front();
			}
		}

		// Texturen, die unveraendert aus einer DDS-Datei stammen (vom DDS-Lader des Spiels angelegt oder von uns aus der
		// Datei neu geladen). Nur diese werden verkleinert: Mods, die Texturen zur Laufzeit erzeugen oder austauschen
		// (RaceMenu-Overlays, Haut-/Gesichtstoenung ...), tragen oft trotzdem einen Dateinamen - ein Neuladen aus der
		// Datei wuerde ihre Aenderung verwerfen (schwarze Gesichter/Texturen gemeldet, 1.0.10).
		// Erkannt wird allein am Kennzeichen am D3D-Objekt (unten). Bis 1.0.60 zusaetzlich ueber Adress-Mengen, die nie
		// schrumpften - eine spaeter an derselben Adresse angelegte fremde Textur galt dann als Datei-Textur.
		std::atomic<bool> g_fileTexTracking{ false };  // DDS-Lader-Hook aktiv

		// Kennzeichen direkt am D3D-Objekt (SetPrivateData): stirbt mit dem Objekt, ueberlebt aber Reset/Vergessen unseres
		// Zustands. Bis 1.0.55 hing "von uns verkleinert" nur an unserer Tabelle - nach jedem Ladebildschirm (oder 120 s
		// ungesehen) galt eine von uns verkleinerte Textur beim Wiederfinden als Originalgroesse bzw. als fremd verkleinert
		// und wurde nie wieder voll geladen (schwarze/pixelige Felsen, "erst beim Vorbeilaufen").
		constexpr W::GUID kTagGuid{ 0x5b0c2e71, 0x9a4d, 0x4c1e, { 0x8f, 0x2a, 0x53, 0x50, 0x53, 0x54, 0x61, 0x67 } };
		constexpr std::uint32_t kTagMagic = 0x53505354;  // "SPST"
		constexpr std::uint32_t kTagFile = 1, kTagOurs = 2;
		struct Tag
		{
			std::uint32_t magic = kTagMagic;
			std::uint32_t flags = 0;
			std::uint32_t fullW = 0, fullH = 0, fullMips = 0;  // 0 = unbekannt (verkleinert geladen, Datei noch nicht geprueft)
			// Obergrenze einer anderen Mod (Texture Downscaler, maxsize beim Laden). Bis 1.0.61 ging sie verloren, sobald die
			// Textur als "von uns" galt - nach einem Ladebildschirm wurde dann bis zur Dateigroesse nachgeladen
			std::uint32_t extCap = 0;
		};

		void SetTag(W::ID3D11Resource* a_res, std::uint32_t a_flags, std::uint32_t a_fullW = 0, std::uint32_t a_fullH = 0, std::uint32_t a_fullMips = 0,
			std::uint32_t a_extCap = 0) noexcept
		{
			if (a_res) {
				const Tag tag{ kTagMagic, a_flags, a_fullW, a_fullH, a_fullMips, a_extCap };
				a_res->SetPrivateData(kTagGuid, sizeof(tag), &tag);
			}
		}

		bool GetTag(W::ID3D11Resource* a_res, Tag& a_out) noexcept
		{
			std::uint32_t size = sizeof(Tag);
			return a_res && a_res->GetPrivateData(kTagGuid, &size, &a_out) >= 0 && size == sizeof(Tag) && a_out.magic == kTagMagic;
		}

		bool ReducedByUsAtLoad(W::ID3D11Resource* a_res)
		{
			Tag tag;
			return GetTag(a_res, tag) && (tag.flags & kTagOurs) != 0;
		}

		bool IsFileTexture(const RE::BSGraphics::Texture* a_r)
		{
			if (!g_fileTexTracking.load(std::memory_order_relaxed)) {
				return true;  // ohne Lader-Hook keine Merkliste - altes Verhalten
			}
			Tag tag;
			return GetTag(a_r->texture, tag) && (tag.flags & kTagFile) != 0;  // ohne Kennzeichen: nicht von uns erkannt -> nie anfassen
		}

		// Das Spiel merkt sich je Shader-Platz die gebundene Textur und bindet nicht neu, wenn der Zeiger gleich ist.
		// Wird die alte nach der Freigabe-Frist zerstoert und landet eine neue an derselben Adresse, glaubt es, sie stecke
		// schon -> Platz ohne gueltige Textur (schwarz). Pixel- und Compute-Plaetze mit der alten Textur daher leeren und
		// als geaendert markieren. In VR gibt es zusaetzlich globale SRV-Platzhalter, deren Dirty-Maske wir nicht aufloesen.
		void ForgetBoundSrv(W::ID3D11ShaderResourceView* a_old) noexcept
		{
			const auto state = a_old ? RE::BSGraphics::RendererShadowState::GetSingleton() : nullptr;
			if (!state) {
				return;
			}
			const auto clearSlots = [a_old](auto& rd) {
				for (std::uint32_t i = 0; i < 16; ++i) {
					if (rd.PSTexture[i] == a_old) {
						rd.PSTexture[i] = nullptr;
						rd.PSResourceModifiedBits |= 1u << i;
					}
					if (rd.CSTexture[i] == a_old) {
						rd.CSTexture[i] = nullptr;
						rd.CSResourceModifiedBits |= 1u << i;
					}
				}
			};
#ifdef SPS_VR
			auto& rd = state->GetVRRuntimeData();
			clearSlots(rd);
			rd.SRVModifiedBits |= 0xFFu;
#else
			auto& rd = state->GetRuntimeData();
			clearSlots(rd);
#endif
		}

		// a_full*: Originalgroesse laut Datei; a_ours: Ersatz ist kleiner als erlaubt (von uns verkleinert)
		void Swap(RE::BSGraphics::Texture* a_r, W::ID3D11Texture2D* a_tex, W::ID3D11ShaderResourceView* a_srv, std::uint64_t a_oldBytes,
			std::uint32_t a_fullW, std::uint32_t a_fullH, std::uint32_t a_fullMips, bool a_ours, std::uint32_t a_extCap)
		{
			// Aufrufer (ApplyResults, Downscale-Schleife in OnFrame) halten die Render-Sperre (TryRenderLock): Texturzeiger der
			// Engine nicht tauschen, waehrend ein Worker-Thread den Kontext benutzt
			SetTag(a_tex, kTagFile | (a_ours ? kTagOurs : 0), a_fullW, a_fullH, a_fullMips, a_extCap);
			ForgetBoundSrv(a_r->resourceView);
			DeferRelease(a_r->texture, a_oldBytes);
			DeferRelease(a_r->resourceView);
			a_r->texture = a_tex;
			a_r->resourceView = a_srv;
		}

		// ---------------- Hintergrund-Thread: Kopf pruefen / neu laden ----------------

		std::atomic<std::uint32_t> g_resetGen{ 0 };  // Reset (Ladebildschirm): aeltere Auftraege gelten nicht mehr

		struct Job
		{
			std::uint32_t                      gen = g_resetGen.load(std::memory_order_relaxed);
			bool                               reload = false;  // false = nur Kopf pruefen
			RE::BSGraphics::Texture*           r = nullptr;
			W::ID3D11Resource*                 expectRes = nullptr;
			std::string                        path;
			std::uint32_t                      fullW = 0, fullH = 0, fullMips = 0, format = 0;
			FormatInfo                         fi;
			std::uint32_t                      skip = 0;  // obere Mip-Stufen weglassen
			W::D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			std::uint64_t                      extraBytes = 0;  // Neuladen: zusaetzlicher VRAM gegenueber jetzt
			float                              priority = 0;    // Neuladen: benoetigt / aktuell - die dringendsten zuerst
			Clock::time_point                  queued = Clock::now();
		};
		// Neuladungen, die so lange in der Schlange warten, verfallen: die Textur ist meist nicht mehr in Sicht, und der
		// Auftrag hielt sie solange fest (Review 1.0.61) - wird sie weiter gebraucht, beauftragt der naechste Durchlauf neu
		constexpr auto kReloadMaxWait = 8s;

		struct Result
		{
			Job                          job;
			std::string                  error;
			FileInfo                     file;
			W::ID3D11Texture2D*          tex = nullptr;
			W::ID3D11ShaderResourceView* srv = nullptr;
			double                       ms = 0;
			double                       mb = 0;
			bool                         expired = false;  // Neuladung zu lange gewartet: nicht ausgefuehrt
		};

		std::mutex              g_qLock;
		std::condition_variable g_qCv;
		std::deque<Job>         g_jobs;
		std::vector<Result>     g_results;
		std::atomic<bool>       g_workerStarted{ false };
		std::atomic<bool>       g_saveRequested{ false };  // gemerkte Groessen speichern (Worker)
		void                    SaveSizes();

		bool SkipBytes(RE::BSResourceNiBinaryStream& a_s, std::uint64_t a_bytes)
		{
			const auto pos = a_s.tell();
			a_s.seek(static_cast<std::int32_t>(a_bytes));
			return a_s.tell() == pos + a_bytes;
		}

		bool DiscardBytes(RE::BSResourceNiBinaryStream& a_s, std::uint64_t a_bytes)
		{
			std::vector<std::byte> buf(std::min<std::uint64_t>(a_bytes, 8u << 20));
			while (a_bytes > 0) {
				const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_bytes, buf.size()));
				if (!a_s.read(buf.data(), n)) {
					return false;
				}
				a_bytes -= n;
			}
			return true;
		}

		// ---------------- RAM-Puffer fuer neu geladene Texturdaten (nur Hintergrund-Thread + Bericht) ----------------
		// Was einmal von der Platte neu geladen wurde, bleibt (bis fRamCacheMB) im RAM. Wechselt die Textur wieder hin und
		// her, kommt sie beim naechsten Mal ohne Plattenzugriff/Entpacken. Am laengsten nicht gebrauchte fliegen zuerst raus.
		struct CacheEntry
		{
			std::vector<std::byte>           data;  // Mip-Stufen ab 'skip' bis zur kleinsten
			std::uint32_t                    skip = 0;
			std::uint32_t                    fullW = 0, fullH = 0, fullMips = 0;
			FormatInfo                       fi;
			std::list<std::string>::iterator lru;
		};
		std::mutex                                  g_cacheLock;
		std::unordered_map<std::string, CacheEntry> g_cache;
		std::list<std::string>                      g_cacheLru;  // vorne = zuletzt benutzt
		std::uint64_t                               g_cacheBytes = 0;
		std::atomic<std::uint32_t>                  g_cacheHits{ 0 }, g_cacheMisses{ 0 };

		std::unordered_map<std::string, std::uint32_t> g_reloadCount;  // Neuladungen je Pfad in dieser Sitzung (unter g_cacheLock)

		std::uint64_t CacheLimit() noexcept { return static_cast<std::uint64_t>(Config::textureStream.ramCacheMB) << 20; }

		void CacheTrim(std::uint64_t a_limit)
		{
			while (g_cacheBytes > a_limit && !g_cacheLru.empty()) {
				const auto it = g_cache.find(g_cacheLru.back());
				if (it != g_cache.end()) {
					g_cacheBytes -= it->second.data.size();
					g_cache.erase(it);
				}
				g_cacheLru.pop_back();
			}
		}

		// Kopie der Daten ab Stufe a_skip, wenn vorhanden
		bool CacheGet(const std::string& a_path, std::uint32_t a_fullW, std::uint32_t a_fullH, std::uint32_t a_fullMips, FormatInfo a_fi, std::uint32_t a_skip,
			std::vector<std::byte>& a_out)
		{
			std::scoped_lock lock(g_cacheLock);
			const auto       it = g_cache.find(a_path);
			if (it == g_cache.end()) {
				return false;
			}
			auto& e = it->second;
			if (e.fullW != a_fullW || e.fullH != a_fullH || e.fullMips != a_fullMips || !(e.fi == a_fi) || e.skip > a_skip) {
				return false;
			}
			std::uint64_t off = 0;
			for (std::uint32_t i = e.skip; i < a_skip; ++i) {
				off += MipBytes(a_fi, std::max(1u, a_fullW >> i), std::max(1u, a_fullH >> i));
			}
			if (off > e.data.size()) {
				return false;
			}
			a_out.assign(e.data.begin() + static_cast<std::ptrdiff_t>(off), e.data.end());
			g_cacheLru.splice(g_cacheLru.begin(), g_cacheLru, e.lru);
			return true;
		}

		void CachePut(const std::string& a_path, std::vector<std::byte>&& a_data, std::uint32_t a_skip, std::uint32_t a_fullW, std::uint32_t a_fullH,
			std::uint32_t a_fullMips, FormatInfo a_fi)
		{
			const auto limit = CacheLimit();
			if (limit == 0 || a_data.size() > limit / 4) {
				return;
			}
			std::scoped_lock lock(g_cacheLock);
			// Nur Texturen, die in dieser Sitzung schon einmal neu geladen wurden (also hin und her wechseln) -
			// einmalige Ladungen (z. B. Auffuellen) wuerden den Puffer sonst sofort mit Nutzlosem fuellen
			if (++g_reloadCount[a_path] < 2) {
				return;
			}
			if (const auto it = g_cache.find(a_path); it != g_cache.end()) {
				if (it->second.skip <= a_skip) {
					return;  // schon mit mindestens so viel Daten vorhanden
				}
				g_cacheBytes -= it->second.data.size();
				g_cacheLru.erase(it->second.lru);
				g_cache.erase(it);
			}
			g_cacheLru.push_front(a_path);
			auto& e = g_cache[a_path];
			e.data = std::move(a_data);
			e.skip = a_skip;
			e.fullW = a_fullW;
			e.fullH = a_fullH;
			e.fullMips = a_fullMips;
			e.fi = a_fi;
			e.lru = g_cacheLru.begin();
			g_cacheBytes += e.data.size();
			CacheTrim(limit);
		}

		void RunJob(Result& a_res)
		{
			const auto& job = a_res.job;
			const auto  t0 = Clock::now();
			std::vector<std::byte> data;
			bool                   fromCache = false;
			if (job.reload && CacheGet(job.path, job.fullW, job.fullH, job.fullMips, job.fi, job.skip, data)) {
				fromCache = true;
				a_res.file.width = job.fullW;
				a_res.file.height = job.fullH;
				a_res.file.mips = job.fullMips;
				a_res.file.fi = job.fi;
				g_cacheHits.fetch_add(1, std::memory_order_relaxed);
			}
			std::unique_ptr<RE::BSResourceNiBinaryStream> stream;
			if (!fromCache) {
			if (job.reload) {
				g_cacheMisses.fetch_add(1, std::memory_order_relaxed);
			}
			stream = std::make_unique<RE::BSResourceNiBinaryStream>(job.path);
			a_res.error = ReadHeader(*stream, a_res.file);
			if (!a_res.error.empty() || !job.reload) {
				return;
			}
			const auto& f = a_res.file;
			if (f.width != job.fullW || f.height != job.fullH || f.mips != job.fullMips || !(f.fi == job.fi)) {
				a_res.error = "file has changed";
				return;
			}
			std::uint64_t skipBytes = 0;
			for (std::uint32_t i = 0; i < job.skip; ++i) {
				skipBytes += MipBytes(f.fi, std::max(1u, f.width >> i), std::max(1u, f.height >> i));
			}
			if (skipBytes > 0 && !SkipBytes(*stream, skipBytes)) {
				// Springen nicht moeglich (z. B. komprimiertes Archiv) -> neu oeffnen und ueberlesen
				stream = std::make_unique<RE::BSResourceNiBinaryStream>(job.path);
				FileInfo again;
				if (!ReadHeader(*stream, again).empty() || !DiscardBytes(*stream, skipBytes)) {
					a_res.error = "read error while skipping";
					return;
				}
			}
			}  // !fromCache (Kopf + Springen)
			const auto&         f = a_res.file;
			const std::uint32_t w = std::max(1u, f.width >> job.skip), h = std::max(1u, f.height >> job.skip);
			const std::uint32_t mips = f.mips - job.skip;
			const auto          bytes = ChainBytes(f.fi, w, h, mips);
			if (fromCache && data.size() < bytes) {
				a_res.error = "RAM buffer incomplete";
				return;
			}
			if (!fromCache) {
			data.resize(bytes);
			for (std::uint64_t done = 0; done < bytes;) {
				const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes - done, 16u << 20));
				if (!stream->read(data.data() + done, n)) {
					a_res.error = "file too short";
					return;
				}
				done += n;
			}
			stream.reset();
			}  // !fromCache (Daten)

			std::vector<W::D3D11_SUBRESOURCE_DATA> init(mips);
			std::uint64_t                          off = 0;
			for (std::uint32_t i = 0; i < mips; ++i) {
				const std::uint32_t mw = std::max(1u, w >> i), mh = std::max(1u, h >> i);
				init[i].sysMem = data.data() + off;
				init[i].sysMemPitch = RowPitch(f.fi, mw);
				init[i].sysMemSlicePitch = static_cast<std::uint32_t>(MipBytes(f.fi, mw, mh));
				off += MipBytes(f.fi, mw, mh);
			}
			W::D3D11_TEXTURE2D_DESC desc{};
			desc.width = w;
			desc.height = h;
			desc.mipLevels = mips;
			desc.arraySize = 1;
			desc.format = static_cast<W::DXGI_FORMAT>(job.format);
			desc.sampleDesc.count = 1;
			desc.usage = W::D3D11_USAGE_IMMUTABLE;
			desc.bindFlags = W::D3D11_BIND_SHADER_RESOURCE;
			if (g_device->CreateTexture2D(&desc, init.data(), &a_res.tex) < 0 || !a_res.tex) {
				a_res.error = "CreateTexture2D failed";
				return;
			}
			auto sd = job.srvDesc;
			sd.texture2D.mostDetailedMip = 0;
			sd.texture2D.mipLevels = static_cast<std::uint32_t>(-1);
			if (g_device->CreateShaderResourceView(a_res.tex, &sd, &a_res.srv) < 0 || !a_res.srv) {
				a_res.tex->Release();
				a_res.tex = nullptr;
				a_res.error = "CreateShaderResourceView failed";
				return;
			}
			a_res.mb = bytes / 1048576.0;
			a_res.ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
			if (!fromCache) {
				CachePut(job.path, std::move(data), job.skip, job.fullW, job.fullH, job.fullMips, job.fi);
			}
		}

		void ApplyResults();
		void PreviewTick();

		void Worker()
		{
			auto lastTick = Clock::now();
			auto lastGpu = Clock::now() - 1s;
			for (;;) {
				Job job;
				bool have = false;
				{
					std::unique_lock lock(g_qLock);
					g_qCv.wait_for(lock, 250ms, [] { return !g_jobs.empty(); });
					if (!g_jobs.empty()) {
						// Datei-Pruefungen in Reihenfolge zuerst, sonst die dringendste Neuladung (bis 1.0.55 Reihenfolge des
						// Szenen-Durchlaufs: ferne Texturen verbrauchten das Budget, nahe Felsen warteten)
						auto pick = g_jobs.begin();
						if (pick->reload) {
							for (auto it = g_jobs.begin(); it != g_jobs.end(); ++it) {
								if (!it->reload) {
									pick = it;
									break;
								}
								if (it->priority > pick->priority) {
									pick = it;
								}
							}
						}
						job = std::move(*pick);
						g_jobs.erase(pick);
						have = true;
					}
				}
				if (have) {
					Result res;
					res.job = std::move(job);
					try {
						if (res.job.reload && Clock::now() - res.job.queued > kReloadMaxWait) {
							res.expired = true;
						} else {
							RunJob(res);
						}
					} catch (const std::exception& e) {
						res.error = e.what();
					} catch (...) {
						res.error = "unknown exception";  // eigener Thread: nichts darf ihn beenden
					}
					{
						std::scoped_lock lock(g_qLock);
						g_results.push_back(std::move(res));
					}
					// Uebernommen wird in OnFrame (Haupt-Thread) bzw. PreviewTick (Menues) - nicht mehr per eigener Task
				}
				if (g_saveRequested.exchange(false, std::memory_order_relaxed)) {
					try {
						SaveSizes();
					} catch (...) {
					}
				}
				if (Clock::now() - lastGpu >= 1s) {
					lastGpu = Clock::now();
					unsigned long long dedicated = 0, shared = 0;
					const bool         queried = GpuMemory::Query(dedicated, shared);
					// Once, as soon as the game holds real amounts (the first queries run in the main menu)
					static bool sourceLogged = false;
					if (static int queries = 0; !sourceLogged && (++queries == 30 || (queried && dedicated >= (512ull << 20)))) {
						sourceLogged = true;
						if (queried) {
							logger::info("TextureStream: process GPU memory from {} - {:.0f} MB in VRAM, {:.0f} MB paged out, DXGI reports {:.0f} MB", GpuMemory::Source(),
								dedicated / 1048576.0, shared / 1048576.0, g_dxgiUsage.load(std::memory_order_relaxed) / 1048576.0);
						} else {
							logger::warn("TextureStream: process GPU memory not available ({}) - VRAM usage from DXGI only, no overflow detection", GpuMemory::Source());
						}
					}
					if (queried) {
						g_procDedicated.store(dedicated, std::memory_order_relaxed);
						if (shared > g_procShared.load(std::memory_order_relaxed) + (32ull << 20)) {
							g_sharedRiseTicks.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
						}
						g_procShared.store(shared, std::memory_order_relaxed);
					}
				}
				// Vorschau-Menues pruefen (laeuft per SKSE-Task auch, wenn das Spiel pausiert)
				if (Clock::now() - lastTick >= 250ms) {
					lastTick = Clock::now();
					if (const auto tasks = SKSE::GetTaskInterface()) {
						tasks->AddTask([] { PreviewTick(); });
					}
				}
			}
		}

		void EnsureWorker()
		{
			if (!g_workerStarted.exchange(true)) {
				std::thread(Worker).detach();
			}
		}

		void Enqueue(Job a_job, bool a_front = false)
		{
			EnsureWorker();
			{
				std::scoped_lock lock(g_qLock);
				if (a_front) {
					g_jobs.push_front(std::move(a_job));
				} else {
					g_jobs.push_back(std::move(a_job));
				}
			}
			g_qCv.notify_one();
		}

		// ---------------- Main-Thread-Logik ----------------

		// Der exclude-String wird moeglicherweise vom Present-Thread geladen. Jeder aufrufende Thread parsed seinen
		// eigenen Snapshot, damit weder der String noch der Token-Vektor gleichzeitig gelesen und geschrieben werden.
		thread_local std::vector<std::pair<std::string, std::uint32_t>> t_excludeTokens;  // Pfadteil, Debug-Kategorie (0 = immer)
		thread_local std::string                                        t_excludeSource;
		std::atomic<std::uint32_t>                                      g_debugInclude{ 0 };
		std::uint32_t                                      g_appliedInclude = 0;  // im Durchlauf zuletzt angewendet (Main-Thread)

		std::uint32_t CategoryOf(std::string_view a_tok) noexcept
		{
			if (a_tok.find("lod") != std::string_view::npos || a_tok.find("terrain") != std::string_view::npos) return kIncludeLod;
			if (a_tok.find("effects") != std::string_view::npos) return kIncludeEffects;
			if (a_tok.find("book") != std::string_view::npos) return kIncludeBooks;
			if (a_tok.find("sky") != std::string_view::npos) return kIncludeSky;
			if (a_tok.find("cubemaps") != std::string_view::npos) return kIncludeCubemaps;
			return 0;
		}

		// Die Debug-Schalter heben einzelne Kategorien auf. Ein Snapshot bleibt waehrend dieser Pruefung unveraendert.
		bool Excluded(const std::string& a_path)
		{
			const auto snapshot = Config::ExcludeSnapshot();
			if (!snapshot) {
				return false;  // fail-open, bevor der erste Snapshot vorhanden ist
			}
			const auto& cfg = *snapshot;
			if (cfg != t_excludeSource) {
				t_excludeSource = cfg;
				t_excludeTokens.clear();
				std::size_t pos = 0;
				while (pos <= cfg.size()) {
					const auto end = cfg.find(',', pos);
					auto       tok = cfg.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
					std::ranges::transform(tok, tok.begin(), [](char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
					std::erase(tok, ' ');
					// Figuren-Pfad steuert der eigene Schalter (bStreamCharacters), nicht die Ausschlussliste
					if (!tok.empty() && tok != "actors\\character\\") {
						const auto cat = CategoryOf(tok);
						t_excludeTokens.emplace_back(std::move(tok), cat);
					}
					if (end == std::string::npos) {
						break;
					}
					pos = end + 1;
				}
			}
			const auto include = g_debugInclude.load(std::memory_order_relaxed);
			return std::ranges::any_of(t_excludeTokens, [&](const auto& t) { return !(t.second & include) && a_path.find(t.first) != std::string::npos; });
		}

		// Koerper, Gesichter, Haare (textures\actors\character\...)
		bool IsCharacterPath(std::string_view a_path) noexcept
		{
			return a_path.find("actors\\character\\") != std::string_view::npos;
		}

		bool BlockedByOtherDownscaler() noexcept;

		bool Active() noexcept
		{
			return Config::textureStream.enabled && Config::masterEnabled.load(std::memory_order_relaxed) && !BlockedByOtherDownscaler();
		}

		// benoetigte Kantenlaenge fuer eine Bildschirmgroesse, unabhaengig von Schaltern (fuer gemerkte Groessen)
		std::uint32_t NeededEdge(const TexState& a_st, float a_needPx) noexcept
		{
			const auto    full = a_st.LimitEdge();
			const float   need = std::max(a_needPx * Config::textureStream.safetyFactor, Config::textureStream.minEdge);
			std::uint32_t p = 4;
			while (p < need && p < full) {
				p <<= 1;
			}
			return std::min(p, full);
		}

		// benoetigte Kantenlaenge fuer eine Bildschirmgroesse (Zweierpotenz, zwischen fMinEdge und Original)
		std::uint32_t WantedEdge(const TexState& a_st, float a_needPx) noexcept
		{
			return Active() ? NeededEdge(a_st, a_needPx) : a_st.LimitEdge();
		}

		bool ReadDesc(W::ID3D11Resource* a_res, W::D3D11_TEXTURE2D_DESC& a_desc) noexcept
		{
			__try {
				W::D3D11_RESOURCE_DIMENSION dim{};
				a_res->GetType(&dim);
				if (dim != W::D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
					return false;
				}
				static_cast<W::ID3D11Texture2D*>(a_res)->GetDesc(&a_desc);
				return true;
			} __except (1) {
				return false;
			}
		}

		std::string NormalizePath(const char* a_name)
		{
			std::string p = a_name ? a_name : "";
			std::ranges::transform(p, p.begin(), [](char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
			if (p.starts_with("data\\")) {
				p.erase(0, 5);
			}
			return p;
		}

		// ---------------- Stufe 3: gemerkte Groessen fuer das Laden (Lade-Threads lesen, Main-Thread schreibt) ----------------

		std::mutex                                     g_sizeLock;
		std::unordered_map<std::string, std::uint32_t> g_loadEdge;  // Pfad -> max. Kantenlaenge beim Laden
		// Obergrenze aus dem Menue: Pfad -> (Obergrenze, gueltige Lade-Kante dafuer) - nur diese Sitzung, unter g_sizeLock
		std::unordered_map<std::string, std::pair<std::uint32_t, std::uint32_t>> g_capLoadEdge;
		std::unordered_set<std::string>                g_neverReduce;  // Laden mit unserer Groesse schlug fehl -> nie wieder
		thread_local std::string                       t_loadPath;     // Pfad der Textur, fuer die LoadMaxSize einen Wert lieferte
		bool                                           g_sizesDirty = false;
		std::atomic<std::uint32_t>                     g_loadedReduced{ 0 };
		std::atomic<std::uint64_t>                     g_totalLoaded{ 0 }, g_totalLoadedReduced{ 0 };  // seit Start (Ladezeit-Zeile)
		// Diagnose Stufe 3 (je Berichtszeitraum)
		std::atomic<std::uint32_t> g_diagPreset{ 0 }, g_diagPresetValue{ 0 };  // maxsize schon vom Aufrufer gesetzt
		std::atomic<std::uint32_t> g_diagCreate{ 0 }, g_diagDDS{ 0 }, g_diagNoSrc{ 0 }, g_diagMiss{ 0 }, g_diagOff{ 0 };
		std::mutex                 g_missLock;
		std::vector<std::string>   g_missSamples;
		thread_local RE::NiSourceTexture*              t_loadingSrc = nullptr;

		constexpr std::string_view kSizesHeader = "# SPS texture sizes v2";

		std::filesystem::path SizesFile()
		{
			auto dir = SKSE::log::log_directory();
			return dir ? *dir / "SPS_TextureSizes.txt" : std::filesystem::path{};
		}

		// a_edge 0 = vergessen (wird wieder voll geladen)
		void RememberEdge(const std::string& a_path, std::uint32_t a_edge)
		{
			if (a_path.empty()) {
				return;
			}
			std::scoped_lock lock(g_sizeLock);
			if (a_edge != 0 && g_neverReduce.contains(a_path)) {
				a_edge = 0;
			}
			if (a_edge == 0) {
				g_sizesDirty |= g_loadEdge.erase(a_path) > 0;
			} else if (auto& e = g_loadEdge[a_path]; e != a_edge) {
				e = a_edge;
				g_sizesDirty = true;
			}
		}

		void RememberCapEdge(const std::string& a_path, std::uint32_t a_cap, std::uint32_t a_edge)
		{
			if (a_path.empty() || a_edge == 0) {
				return;
			}
			std::scoped_lock lock(g_sizeLock);
			if (!g_neverReduce.contains(a_path)) {
				g_capLoadEdge[a_path] = { a_cap, a_edge };
			}
		}

		bool HasRememberedEdge(const std::string& a_path)
		{
			std::scoped_lock lock(g_sizeLock);
			return g_loadEdge.contains(a_path);
		}

		void LoadSizes()
		{
			// Umbenennung SkyrimPerf -> SPS (1.0.1): gemerkte Groessen aus der alten Datei uebernehmen
			if (const auto dir = SKSE::log::log_directory(); dir) {
				std::error_code ec;
				const auto      old = *dir / "SkyrimPerf_TextureSizes2.txt";
				if (!std::filesystem::exists(SizesFile(), ec) && std::filesystem::exists(old, ec)) {
					std::filesystem::copy_file(old, SizesFile(), ec);
					logger::info("TextureStream: remembered sizes migrated from SkyrimPerf_TextureSizes2.txt{}", ec ? " - ERROR: " + ec.message() : "");
				}
			}
			std::ifstream in(SizesFile());
			std::string   line;
			std::size_t   n = 0;
			// Formatkennung: Dateien aelterer Versionen (ohne Kennung) koennen Groessen von Figuren-Texturen aus der Zeit
			// vor 1.0.5 enthalten -> einmal verwerfen und beim Spielen neu lernen
			if (std::getline(in, line) && line != kSizesHeader) {
				logger::info("TextureStream: remembered sizes of an older version discarded - they are learned again while playing");
				return;
			}
			while (std::getline(in, line)) {
				const auto bar = line.find('|');
				if (bar == std::string::npos) {
					continue;
				}
				const auto edge = static_cast<std::uint32_t>(std::strtoul(line.c_str(), nullptr, 10));
				if (edge >= 64 && !Excluded(line.substr(bar + 1))) {
					g_loadEdge[line.substr(bar + 1)] = edge;
					++n;
				}
			}
			logger::info("TextureStream: {} remembered texture sizes loaded", n);
		}

		void SaveSizes()
		{
			const auto markDirty = [] {
				std::scoped_lock lock(g_sizeLock);
				g_sizesDirty = true;
			};
			try {
				std::vector<std::pair<std::string, std::uint32_t>> copy;
				{
					std::scoped_lock lock(g_sizeLock);
					if (!g_sizesDirty) {
						return;
					}
					g_sizesDirty = false;
					copy.assign(g_loadEdge.begin(), g_loadEdge.end());
				}
				const auto    file = SizesFile();
				const auto    tmp = std::filesystem::path(file).concat(".tmp");
				std::ofstream out(tmp, std::ios::trunc);
				out << kSizesHeader << '\n';
				for (const auto& [path, edge] : copy) {
					out << edge << '|' << path << '\n';
				}
				out.close();
				std::error_code ec;
				if (!out) {
					std::filesystem::remove(tmp, ec);  // Platte voll / gesperrt: alte Datei behalten, spaeter erneut
					markDirty();
					return;
				}
				std::filesystem::rename(tmp, file, ec);
				if (ec) {
					std::error_code removeEc;
					std::filesystem::remove(tmp, removeEc);
					markDirty();
					logger::warn("TextureStream: remembered sizes could not be saved: {}", ec.message());
				}
			} catch (...) {
				markDirty();  // auch ein Exception vor dem Rename darf den Speicherversuch nicht verwerfen
			}
		}

		// Lade-Thread: maxsize fuer die gerade geladene Textur (0 = unbegrenzt)
		std::uint64_t LoadMaxSize() noexcept
		{
			const auto src = t_loadingSrc;
			if (!src) {
				g_diagNoSrc.fetch_add(1, std::memory_order_relaxed);
				return 0;
			}
			if (Config::textureStream.budgetMode) {
				RefreshVramThrottled();
			}
			const bool remembered = Config::textureStream.loadReduced && LoadPressure();
			const auto cap = g_userCapLoad.load(std::memory_order_relaxed);
			if (!Active() || (!remembered && cap == 0)) {
				g_diagOff.fetch_add(1, std::memory_order_relaxed);
				return 0;
			}
			try {
				const auto path = NormalizePath(src->name.c_str());
				// Figuren-Texturen nie schon beim Laden verkleinern (auch nicht mit bStreamCharacters): RaceMenu legt beim
				// Zellenladen im Hintergrund Overlays auf die Koerper und stuerzte dabei zweimal ab (skee64+D9830, Drachenfeste,
				// 08.10., nur mit eingeschaltetem Schalter). Verkleinert wird hoechstens spaeter im laufenden Spiel.
				if (IsCharacterPath(path)) {
					return 0;
				}
				std::scoped_lock lock(g_sizeLock);
				// Obergrenze: nur mit bekannter, gueltiger Kante (aus der Datei-Groesse berechnet) - sonst voll laden und
				// gleich danach per GPU verkleinern (krumme Masse: Laden mit falscher Groesse liefert keine Textur)
				std::uint64_t edge = 0;
				if (cap != 0) {
					if (const auto c = g_capLoadEdge.find(path); c != g_capLoadEdge.end() && c->second.first == cap) {
						edge = c->second.second;
					}
				}
				if (remembered) {
					if (const auto it = g_loadEdge.find(path); it != g_loadEdge.end()) {
						edge = edge == 0 ? it->second : std::min<std::uint64_t>(edge, it->second);  // beim Lernen schon geprueft (SafeLoadEdge)
					} else {
						g_diagMiss.fetch_add(1, std::memory_order_relaxed);
						std::scoped_lock missLock(g_missLock);
						if (g_missSamples.size() < 5) {
							g_missSamples.push_back(path);
						}
					}
				}
				if (edge == 0) {
					return 0;
				}
				g_loadedReduced.fetch_add(1, std::memory_order_relaxed);
				g_totalLoadedReduced.fetch_add(1, std::memory_order_relaxed);
				t_loadPath = path;
				return edge;
			} catch (...) {
				return 0;
			}
		}

		// ID 70716 (NiSourceTexture anlegen, Dateiname @0x20) ruft bei +0x198 per Renderer-vtable (call [rax+0xD0]) das
		// Anlegen der Renderer-Textur auf. In Vanilla landet das bei ID 108531 -> 77301 -> 77533; mit Mods (gemessen 0.19.5)
		// kann dort eine fremde Funktion sitzen, die 77533 direkt aufruft -> Textur hier merken, maxsize am Anfang von 77533.
		struct CreateRenderData
		{
			static void thunk(void* a_renderer, RE::NiSourceTexture* a_src)
			{
				g_diagCreate.fetch_add(1, std::memory_order_relaxed);
				const auto prev = t_loadingSrc;
				t_loadingSrc = a_src;
				func(a_renderer, a_src);
				t_loadingSrc = prev;
			}
			static inline void (*func)(void*, RE::NiSourceTexture*) = nullptr;
		};

		// ID 77533 = DDS laden (DirectXTK-Variante), a5 = maxsize; Detour am Funktionsanfang (jeder Aufrufer)
		struct LoadDDS
		{
			static std::int32_t thunk(void* a_device, void* a_stream, void** a_out, void* a_header, std::uint64_t a_maxSize, std::uint64_t a_6)
			{
				g_diagDDS.fetch_add(1, std::memory_order_relaxed);
				g_totalLoaded.fetch_add(1, std::memory_order_relaxed);
				// Eine andere Mod kann schon eine Obergrenze mitgeben -> der kleinere Wert gilt (verkleinert nur, nie groesser)
				if (a_maxSize != 0) {
					g_diagPreset.fetch_add(1, std::memory_order_relaxed);
					g_diagPresetValue.store(static_cast<std::uint32_t>(std::min<std::uint64_t>(a_maxSize, UINT32_MAX)), std::memory_order_relaxed);
				}
				t_loadPath.clear();
				const auto preset = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_maxSize, UINT32_MAX));
				bool       changed = false;
				if (const auto ours = LoadMaxSize(); ours != 0 && (a_maxSize == 0 || ours < a_maxSize)) {
					a_maxSize = ours;
					changed = true;
				}
				const auto result = func(a_device, a_stream, a_out, a_header, a_maxSize, a_6);
				// a_out ist das Textur-Objekt der Engine (BSGraphics::Texture, Aufrufer AE 77301 setzt danach +0x20) -
				// gemerkt wird das darin angelegte D3D-Objekt
				if (result >= 0 && a_out && *a_out) {
					// mit unserer Groesse geladen: die fremde Vorgabe merken (sonst erkennt sie die Datei-Pruefung, siehe ApplyProbe)
					SetTag(static_cast<RE::BSGraphics::Texture*>(*a_out)->texture, kTagFile | (changed ? kTagOurs : 0), 0, 0, 0, changed ? preset : 0);
				}
				// Sicherheitsnetz: schlaegt das Laden mit unserer Groesse fehl, diese Textur nie wieder verkleinert laden
				// (0.20.5: zwei Ladenschilder mit krummen Massen -> nicht durch 4 teilbar -> ohne Textur)
				if (changed && result < 0 && !t_loadPath.empty()) try {
					{
						std::scoped_lock lock(g_sizeLock);
						g_neverReduce.insert(t_loadPath);
						g_loadEdge.erase(t_loadPath);
						g_sizesDirty = true;
					}
					logger::warn("[TextureStream] loading with maxsize {} failed (0x{:X}) - will never be loaded reduced again: {}", a_maxSize,
						static_cast<std::uint32_t>(result), t_loadPath);
				} catch (...) {
				}
				return result;
			}
			static inline std::int32_t (*func)(void*, void*, void**, void*, std::uint64_t, std::uint64_t) = nullptr;
		};

		// maxsize fuer den DDS-Lader, der beim Laden garantiert eine gueltige Textur ergibt (0 = voll laden).
		// Bildet DirectXTK nach: oberste Stufen weglassen, solange Breite oder Hoehe > maxsize. Blockformate brauchen
		// durch 4 teilbare Masse der neuen obersten Stufe - bei krummen Originalmassen sonst Ladefehler.
		std::uint32_t SafeLoadEdge(const TexState& a_st, std::uint32_t a_edge) noexcept
		{
			if (a_edge == 0 || a_edge >= a_st.FullEdge() || a_st.fullMips <= 1) {
				return 0;
			}
			std::uint32_t skip = 0;
			while (skip + 1 < a_st.fullMips && (std::max(1u, a_st.fullW >> skip) > a_edge || std::max(1u, a_st.fullH >> skip) > a_edge)) {
				++skip;
			}
			const std::uint32_t w = std::max(1u, a_st.fullW >> skip), h = std::max(1u, a_st.fullH >> skip);
			if (skip == 0 || w > a_edge || h > a_edge || (a_st.fi.bc && (w % 4 != 0 || h % 4 != 0))) {
				return 0;
			}
			return a_edge;
		}

		// a_priority: benoetigt / aktuell (ab 4 = sehr nah, laeuft auch ueber das Budget)
		void QueueReload(TexState& a_st, RE::BSGraphics::Texture* a_r, std::uint32_t a_targetEdge, float a_priority)
		{
			if (Clock::now() < a_st.retryAfter) {
				return;
			}
			std::uint32_t skip = 0;
			while ((a_st.FullEdge() >> (skip + 1)) >= a_targetEdge && skip + 1 < a_st.fullMips) {
				++skip;
			}
			// Blockformate: neue oberste Stufe muss durch 4 teilbar sein (krumme Originalmasse) - sonst lieber groesser
			while (skip > 0 && a_st.fi.bc && ((std::max(1u, a_st.fullW >> skip) % 4) != 0 || (std::max(1u, a_st.fullH >> skip) % 4) != 0)) {
				--skip;
			}
			Job job;
			job.reload = true;
			job.r = a_r;
			job.expectRes = a_st.res;
			job.path = a_st.path;
			job.fullW = a_st.fullW;
			job.fullH = a_st.fullH;
			job.fullMips = a_st.fullMips;
			job.format = a_st.format;
			job.fi = a_st.fi;
			job.skip = skip;
			job.priority = a_priority;
			if (!a_r->resourceView) {
				return;
			}
			a_r->resourceView->GetDesc(&job.srvDesc);
			if (static_cast<int>(job.srvDesc.viewDimension) != 4) {  // TEXTURE2D
				a_st.eligible = false;
				return;
			}
			const std::uint64_t now = ChainBytes(a_st.fi, a_st.curW, a_st.curH, a_st.curMips);
			const std::uint64_t then = ChainBytes(a_st.fi, std::max(1u, a_st.fullW >> skip), std::max(1u, a_st.fullH >> skip), a_st.fullMips - skip);
			job.extraBytes = then > now ? then - now : 0;
			// Budget-Modus: nur so viel gleichzeitig neu laden, wie bis zum Puffer passt (laufende und gerade fertige
			// Auftraege mitgezaehlt). 1.0.50: Obergrenze 1K -> unbegrenzt lud 817 Texturen (8,4 GB) in einer Minute,
			// VRAM 104 %, 1,8 GB ausgelagert. Bis 128 MB laufen immer, damit nahe Texturen auch bei Knappheit nachkommen.
			// Ohne Platz bis zur Reserve laufen nur noch begrenzt viele gleichzeitig: sehr nahe (Bedarf >= 4x aktuell) bis 128 MB,
			// alle anderen bis 32 MB. 1.0.56 liess sehr nahe unbegrenzt zu (3,9 GB/min bei 93 % VRAM), bis 1.0.55 alle bis 128 MB.
			const std::uint64_t cap = (a_priority >= 4.0f ? 128ull : 32ull) * 1048576;
			if (Active() && Config::textureStream.budgetMode && g_inflightUp >= cap) {
				if (const double freeMB = FreeMBForReload(); freeMB >= 0.0 &&
					(freeMB - Config::textureStream.reserveMB) * 1048576.0 - static_cast<double>(g_inflightUp) < static_cast<double>(job.extraBytes)) {
					return;
				}
			}
			g_inflightUp += job.extraBytes;
			a_st.busy = true;
			Enqueue(std::move(job));
		}

		void QueueProbe(TexState& a_st, RE::BSGraphics::Texture* a_r)
		{
			Job job;
			job.r = a_r;
			job.expectRes = a_st.res;
			job.path = a_st.path;
			a_st.probe = Probe::kPending;
			a_st.busy = true;
			Enqueue(std::move(job), true);  // nur der Dateikopf - vor grossen Neuladungen (nach dem Laden staute sich das)
		}

		// Ergebnis der Datei-Pruefung je Pfad fuer die Sitzung: nach Ladebildschirmen dieselben Texturen ohne neuen
		// Lesezugriff einordnen (nach dem Laden lag der VRAM ~1 min bei 98-100 %, waehrend alles neu geprueft wurde)
		std::unordered_map<std::string, FileInfo> g_probeCache;  // Main-Thread

		// Datei-Werte uebernehmen; false = passt nicht zum Objekt im Spiel
		bool ApplyProbe(TexState& a_st, const FileInfo& a_f, std::string& a_why)
		{
			// Datei = Original; das D3D-Objekt kann schon verkleinert sein (von uns oder fremd)
			std::uint32_t skip = 0;
			while (skip < 16 && (a_f.width >> skip) > a_st.curW) {
				++skip;
			}
			const bool match = a_f.fi == a_st.fi && (a_f.width >> skip) == a_st.curW && std::max(1u, a_f.height >> skip) == a_st.curH && a_f.mips >= skip + 1 &&
			                   a_f.mips - skip == a_st.curMips;
			if (!match) {
				a_why = std::format("file {}x{} {} mips, in game {}x{} {} mips", a_f.width, a_f.height, a_f.mips, a_st.curW, a_st.curH, a_st.curMips);
				return false;
			}
			a_st.fullW = a_f.width;
			a_st.fullH = a_f.height;
			a_st.fullMips = a_f.mips;
			a_st.probe = Probe::kOk;
			if (skip > 0 && !a_st.ours) {
				a_st.extCap = a_st.CurEdge();  // fremd verkleinert geladen -> nie groesser laden
			}
			return true;
		}

		std::uint32_t g_passId = 1;

		// Textur wurde an einem Objekt gefunden, das a_needPx Pixel gross erscheint
		// Zeitpunkt fuer "zuletzt gesehen": einmal je Durchlauf-Abschnitt bzw. Vorschau-Tick gesetzt (Main-Thread). Bis 1.0.62
		// fragte OnSeen die Uhr fuer jede gesehene Textur ab (~100 000 Mal je Durchlauf)
		Clock::time_point g_sightNow = Clock::now();

		void OnSeen(RE::NiSourceTexture* a_src, float a_needPx, bool a_skinned)
		{
			const auto r = a_src->rendererTexture;
			if (!r || !r->texture) {
				return;
			}
			auto [it, inserted] = g_tex.try_emplace(r);
			auto& st = it->second;
			// Auch bei anderem Dateinamen neu aufbauen: gibt das Spiel eine Textur frei und legt eine andere an derselben
			// Adresse an, wuerde sonst beim Neuladen die alte Datei in das neue Objekt geladen (falsche Textur)
			if (inserted || st.res != r->texture || st.name != a_src->name.c_str()) {
				// neu oder vom Spiel ersetzt: Zustand aus dem D3D-Objekt neu aufbauen
				const bool busy = st.busy;
				st = TexState{};
				st.busy = busy;
				st.res = r->texture;
				st.name = a_src->name.c_str();
				W::D3D11_TEXTURE2D_DESC d{};
				if (ReadDesc(st.res, d)) {
					st.curW = st.fullW = d.width;
					st.curH = st.fullH = d.height;
					st.curMips = st.fullMips = d.mipLevels;
					st.format = static_cast<std::uint32_t>(d.format);
					st.fi = InfoOf(st.format);
					st.path = NormalizePath(a_src->name.c_str());
				st.isCharacter = IsCharacterPath(st.path);
					// Nur unveraenderliche Datei-Texturen: keine Render-Ziele, schreibbaren oder dynamischen (Mods erzeugen solche zur
				// Laufzeit, z. B. RaceMenu-Overlays - liegt eine an der Adresse einer alten Datei-Textur, galt sie sonst als Datei)
				const bool plain = d.bindFlags == W::D3D11_BIND_SHADER_RESOURCE && d.cpuAccessFlags == 0 &&
				                   (d.usage == W::D3D11_USAGE_DEFAULT || d.usage == W::D3D11_USAGE_IMMUTABLE);
				st.eligibleBase = plain && d.arraySize == 1 && d.sampleDesc.count == 1 && !(d.miscFlags & 0x4) && d.mipLevels > 1 && st.fi.bytes > 0 &&
					                  st.path.starts_with("textures\\") && st.path.ends_with(".dds") && IsFileTexture(r);
					st.eligible = st.eligibleBase && !Excluded(st.path);
					st.ours = ReducedByUsAtLoad(st.res);
					if (Tag tag; st.ours && GetTag(st.res, tag)) {
						st.extCap = tag.extCap;
					}
					// Von uns ersetzt (Verkleinern/Neuladen): Originalgroesse steht am Objekt - keine Datei-Pruefung noetig
					bool known = false;
					if (Tag tag; st.ours && GetTag(st.res, tag) && tag.fullW >= st.curW && tag.fullH >= st.curH && tag.fullMips >= st.curMips && tag.fullMips > 0) {
						st.fullW = tag.fullW;
						st.fullH = tag.fullH;
						st.fullMips = tag.fullMips;
						st.probe = Probe::kOk;
						known = true;
						if (st.Reduced()) {
							++g_stats.recognized;
						}
					}
					// Datei in dieser Sitzung schon geprueft -> sofort einordnen, sonst bei evtl. verkleinertem Laden (Stufe 3)
					// die Originalgroesse aus der Datei holen, damit ein naheliegendes Objekt gleich wieder voll wird
					if (st.eligible && !st.busy && !known) {
						if (const auto pc = g_probeCache.find(st.path); pc != g_probeCache.end()) {
							std::string why;
							if (!ApplyProbe(st, pc->second, why)) {
								st.probe = Probe::kNone;  // anderes Objekt unter demselben Pfad - bei Bedarf neu pruefen
							}
						} else if (st.ours || HasRememberedEdge(st.path)) {
							QueueProbe(st, r);
						}
					}
				}
			}
			st.lastSeen = g_sightNow;
			if (a_skinned) {
				st.skinPass = g_passId;
			}
			// Koerper/Gesicht/Haare nur mit eigenem Schalter (schwarze/lila Gesichter 1.0.8) - sonst immer voll
			if (st.isCharacter ? !Config::textureStream.streamCharacters : (a_skinned && !Config::textureStream.streamClothing)) {
				a_needPx = 1.0e6f;
			}
			if (st.passId != g_passId) {
				st.passId = g_passId;
				st.passNeed = 0;
			}
			st.passNeed = std::max(st.passNeed, a_needPx);
			if (!st.eligible) {
				return;
			}
			if (!st.hold) {
				st.hold.reset(a_src);
			}
			// zu klein fuer diesen Abstand -> sofort groesser laden (mit einer Stufe Reserve)
			if (st.Reduced() && !st.busy && st.probe == Probe::kOk) {
				if (WantedEdge(st, a_needPx / UpMargin()) > st.CurEdge()) {
					QueueReload(st, r, UpTarget(WantedEdge(st, a_needPx), st.LimitEdge()), a_needPx / static_cast<float>(std::max(1u, st.CurEdge())));
				}
			}
		}

		// ---------------- Verkleinern per GPU-Kopie (Main-Thread) ----------------

		struct DownJob
		{
			RE::BSGraphics::Texture*           r;
			RE::NiPointer<RE::NiSourceTexture> src;
			std::uint32_t                      targetEdge;
			bool                               cap = false;  // Obergrenze aus dem Menue - auch ohne VRAM-Knappheit
		};
		std::deque<DownJob> g_down;

		// a_freed: frei werdender Speicher (fuer das Budget pro Frame)
		void Downscale(const DownJob& a_job, std::uint64_t& a_freed)
		{
			a_freed = 0;
			const auto it = g_tex.find(a_job.r);
			if (it == g_tex.end()) {
				return;
			}
			auto& st = it->second;
			st.busy = false;
			const auto r = a_job.r;
			if (!a_job.src || a_job.src->rendererTexture != r || r->texture != st.res || !r->resourceView || !g_device || !g_context) {
				return;
			}
			// Unter Druck stauen sich Auftraege; bis zur Ausfuehrung kann das Objekt nah sein (der Spieler laeuft darauf zu).
			// Nur verwerfen, wenn es so nah ist, dass es sofort wieder vergroessert wuerde (gleiche Schwelle wie beim Neuladen).
			// 1.0.56 verwarf zusaetzlich alles aelter als 2 s und schon bei kleinstem Mehrbedarf -> unter Druck wurde kaum
			// noch verkleinert, VRAM 107 %, 2 GB ausgelagert (Stadt, Test 13.10.)
			if (!a_job.cap && st.passId == g_passId && WantedEdge(st, st.passNeed / UpMargin()) >= st.CurEdge()) {
				++g_stats.downsSkipped;
				return;
			}
			std::uint32_t drop = 0;
			while ((st.CurEdge() >> (drop + 1)) >= a_job.targetEdge && drop + 1 < st.curMips) {
				++drop;
			}
			// Blockformate: oberste Stufe muss durch 4 teilbar sein
			while (drop > 0 && st.fi.bc && ((std::max(1u, st.curW >> drop) % 4) != 0 || (std::max(1u, st.curH >> drop) % 4) != 0)) {
				--drop;
			}
			if (drop == 0) {
				return;
			}
			W::D3D11_TEXTURE2D_DESC desc{};
			desc.width = std::max(1u, st.curW >> drop);
			desc.height = std::max(1u, st.curH >> drop);
			desc.mipLevels = st.curMips - drop;
			desc.arraySize = 1;
			desc.format = static_cast<W::DXGI_FORMAT>(st.format);
			desc.sampleDesc.count = 1;
			desc.usage = W::D3D11_USAGE_DEFAULT;
			desc.bindFlags = W::D3D11_BIND_SHADER_RESOURCE;
			W::ID3D11Texture2D* tex = nullptr;
			if (g_device->CreateTexture2D(&desc, nullptr, &tex) < 0 || !tex) {
				st.eligible = false;
				return;
			}
			W::D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			r->resourceView->GetDesc(&sd);
			if (static_cast<int>(sd.viewDimension) != 4) {
				tex->Release();
				st.eligible = false;
				return;
			}
			sd.texture2D.mostDetailedMip = 0;
			sd.texture2D.mipLevels = static_cast<std::uint32_t>(-1);
			W::ID3D11ShaderResourceView* srv = nullptr;
			if (g_device->CreateShaderResourceView(tex, &sd, &srv) < 0 || !srv) {
				tex->Release();
				st.eligible = false;
				return;
			}
			// Immediate Context ausserhalb der Engine-Draws (Player-Update): die Downscale-Schleife in OnFrame haelt die Render-Sperre
			for (std::uint32_t i = 0; i < desc.mipLevels; ++i) {
				g_context->CopySubresourceRegion(tex, i, 0, 0, 0, st.res, i + drop, nullptr);
			}
			const auto oldBytes = ChainBytes(st.fi, st.curW, st.curH, st.curMips);
			Swap(r, tex, srv, oldBytes, st.fullW, st.fullH, st.fullMips, true, st.extCap);
			a_freed = oldBytes - ChainBytes(st.fi, desc.width, desc.height, desc.mipLevels);
			st.res = tex;
			st.curW = desc.width;
			st.curH = desc.height;
			st.curMips = desc.mipLevels;
			st.ours = true;
			st.hold = a_job.src;
			if (st.lastReload.time_since_epoch().count() != 0 && Clock::now() - st.lastReload < 60s) {
				++g_stats.pingPong;
			}
			++g_stats.downs;
			++g_act.downs;
			g_act.downMB += a_freed / 1048576.0;
		}

		// ---------------- Ergebnisse des Hintergrund-Threads uebernehmen (Main-Thread) ----------------

		void LogFail(const std::string& a_path, const std::string& a_err)
		{
			// je Datei einmal pro Sitzung (dieselben Gesichtstexturen standen nach jedem Laden erneut im Log)
			static std::unordered_set<std::string> logged;
			if (g_failLogged < 30 && logged.insert(a_path).second) {
				++g_failLogged;
				logger::info("[TextureStream] cannot be downscaled: {} ({})", a_path, a_err);
			}
		}

		// Gerade Verkleinertes gilt 3 s lang als frei, gerade Nachgeladenes 3 s als belegt (bis es in der VRAM-Anzeige
		// angekommen ist). Laeuft mit jeder Uebernahme - auch in pausierten Menues (dort nur PreviewTick, bis 1.0.60 blieb
		// das Budget dort voll und Vorschauen wurden nicht scharf)
		void DrainSettled() noexcept
		{
			const auto now = Clock::now();
			while (!g_upSettle.empty() && now - g_upSettle.front().first > 3s) {
				g_inflightUp -= std::min(g_inflightUp, g_upSettle.front().second);
				g_upSettle.pop_front();
			}
			while (!g_recentFreed.empty() && now - g_recentFreed.front().first > 3s) {
				g_recentFreedBytes.fetch_sub(std::min(g_recentFreedBytes.load(std::memory_order_relaxed), g_recentFreed.front().second), std::memory_order_relaxed);
				g_recentFreed.pop_front();
			}
			RefreshVramThrottled();
		}

		void ApplyResults()
		{
			DrainSettled();
			std::scoped_lock state(g_stateLock);
			std::vector<Result> results;
			{
				std::scoped_lock lock(g_qLock);
				results.swap(g_results);
			}
			if (results.empty()) {
				ProcessDeferred();
				return;
			}
			// Einsetzen tauscht Texturzeiger der Engine: nur mit der Render-Sperre. Belegt (anderer Thread) -> alles im
			// naechsten Frame, nie darauf warten (1.0.74 wartete, Einfrieren beim Aendern der Texturgroesse, Nexus)
			const TryRenderLock renderLock;
			if (!renderLock) {
				std::scoped_lock lock(g_qLock);
				g_results.insert(g_results.begin(), std::make_move_iterator(results.begin()), std::make_move_iterator(results.end()));
				++g_stats.renderLockBusy;
				ProcessDeferred();
				return;
			}
			// Neu geladene Texturen nach Datenmenge pro Frame einsetzen (1.0.13: 14 Stueck / 112 MB in einem Frame fielen
			// mit einem 246-ms-Frame zusammen) - der Rest wartet auf die naechsten Frames
			// Zeitfenster statt Frame-Zaehler: in Menues (Spiel pausiert) laeuft nur PreviewTick
			std::vector<Result> later;
			if (const auto now = Clock::now(); now - g_swapWindow >= 12ms) {
				g_swapWindow = now;
				g_swapMB = 0;
			}
			for (auto& res : results) {
				const auto& job = res.job;
				if (job.reload && res.error.empty() && g_swapMB >= kSwapMBPerFrame) {
					later.push_back(std::move(res));
					continue;
				}
				if (job.gen != g_resetGen.load(std::memory_order_relaxed)) {
					// vor einem Reset beauftragt: der Eintrag ist weg, die Adresse evtl. neu vergeben - nur freigeben
					if (res.tex) {
						res.tex->Release();
					}
					if (res.srv) {
						res.srv->Release();
					}
					continue;
				}
				// erst nach 3 s abziehen: so lange braucht die VRAM-Anzeige, bis der neue Speicher darin auftaucht
				g_upSettle.emplace_back(Clock::now(), job.extraBytes);
				const auto it = g_tex.find(job.r);
				// Erst pruefen, ob wir die Textur noch halten - erst dann job.r anfassen (sonst evtl. freigegebener Speicher)
				const bool held = it != g_tex.end() && it->second.hold && it->second.hold->rendererTexture == job.r;
				const bool valid = held && it->second.res == job.expectRes && job.r->texture == job.expectRes && it->second.path == job.path;
				if (it != g_tex.end()) {
					it->second.busy = false;  // je Textur laeuft hoechstens ein Auftrag
				}
				if (res.expired) {
					++g_stats.upExpired;
					continue;
				}
				if (!job.reload) {
					if (!valid) {
						continue;
					}
					auto& st = it->second;
					const auto& f = res.file;
					if (!res.error.empty()) {
						st.probe = Probe::kBad;
						st.eligible = false;
						++g_stats.probesBad;
						LogFail(st.path, res.error);
						continue;
					}
					std::string why;
					if (!ApplyProbe(st, f, why)) {
						st.probe = Probe::kBad;
						st.eligible = false;
						++g_stats.probesBad;
						LogFail(st.path, why);
						continue;
					}
					try {
						g_probeCache[st.path] = f;
					} catch (...) {
					}
					continue;
				}
				// Neu geladen
				const bool alive = valid;
				if (!res.error.empty() || !alive) {
					if (res.tex) {
						res.tex->Release();
					}
					if (res.srv) {
						res.srv->Release();
					}
					if (!res.error.empty()) {
						++g_stats.upFails;
						if (it != g_tex.end()) {
							// Nicht gleich aufgeben (bis 1.0.55 blieb die Textur nach einem Fehler fuer immer klein, z. B. bei
							// kurzem VRAM-Mangel) - erst nach drei Fehlern in Folge
							auto& fst = it->second;
							if (++fst.fails >= 3) {
								fst.eligible = false;
								LogFail(job.path, "reload: " + res.error);
							} else {
								fst.retryAfter = Clock::now() + std::chrono::seconds(10 * fst.fails);
							}
						}
					}
					continue;
				}
				auto& st = it->second;
				Swap(job.r, res.tex, res.srv, ChainBytes(st.fi, st.curW, st.curH, st.curMips), job.fullW, job.fullH, job.fullMips, job.skip > 0, st.extCap);
				st.res = res.tex;
				st.curW = std::max(1u, job.fullW >> job.skip);
				st.curH = std::max(1u, job.fullH >> job.skip);
				st.curMips = job.fullMips - job.skip;
				st.ours = job.skip > 0;
				st.fails = 0;
				st.lastReload = Clock::now();
				const double mb = ChainBytes(st.fi, st.curW, st.curH, st.curMips) / 1048576.0;
				++g_act.reloads;
				g_act.reloadMB += mb;
				g_swapMB += mb;
				++g_stats.ups;
				g_stats.upMs += res.ms;
				g_stats.upMB += res.mb;
			}
			if (!later.empty()) {
				std::scoped_lock lock(g_qLock);
				g_results.insert(g_results.begin(), std::make_move_iterator(later.begin()), std::make_move_iterator(later.end()));
			}
			ProcessDeferred();
		}

		// ---------------- Szenen-Durchlauf ----------------

		std::vector<RE::NiPointer<RE::NiAVObject>> g_stack;
		bool                                       g_passActive = false;
		Clock::time_point                          g_passStart{};
		Clock::time_point                          g_passEnd{};
		Clock::duration                            g_lastPassDuration{};
		std::uint32_t                              g_passFrames = 0, g_passNodes = 0;
		double                                     g_passMs = 0;
		float                                      g_camX = 0, g_camY = 0, g_camZ = 0;
		float                                      g_pixelsPerUnit = 1000.0f;

		constexpr std::uint32_t kMaxTextures = 128;

		// Texturen eines Materials (SEH: Material wird evtl. gerade umgebaut)
		int SafeGather(RE::BSLightingShaderMaterialBase* a_material, RE::NiSourceTexture** a_out) noexcept
		{
			__try {
				std::uint32_t count = a_material->GetTextures(a_out);
				return static_cast<int>(std::min(count, kMaxTextures));
			} __except (1) {
				return -1;
			}
		}

		// Wurzelknoten der Figur (traegt die Referenz als UserData), null = nicht gefunden -> Textur bleibt voll
		RE::NiAVObject* FigureAnchor(RE::NiAVObject* a_obj) noexcept
		{
			auto obj = a_obj;
			for (int depth = 0; obj && depth < 32; ++depth, obj = obj->parent) {
				if (SceneUtil::OwnUserData(obj)) {  // GetUserData lieferte schon am Mesh die geerbte Referenz -> Mesh statt Wurzel
					return obj;
				}
			}
			return nullptr;
		}

		void VisitGeometry(RE::BSGeometry* a_geom, float a_forceNeed)
		{
			const auto prop = a_geom->GetGeometryRuntimeData().shaderProperty.get();
			const auto lsp = prop ? netimmerse_cast<RE::BSLightingShaderProperty*>(prop) : nullptr;
			const auto material = lsp ? static_cast<RE::BSLightingShaderMaterialBase*>(lsp->material) : nullptr;
			if (!material) {
				// Effekt-Objekte (Feuer, Rauch, Magie, manche Blut-Effekte) teilen Texturdateien mit normalen Objekten: deren
				// Bedarf mitzaehlen, sonst wird eine Textur wegen eines fernen Objekts verkleinert, die ein Effekt nah zeigt
				const auto esp = prop ? netimmerse_cast<RE::BSEffectShaderProperty*>(prop) : nullptr;
				const auto emat = esp ? static_cast<RE::BSEffectShaderMaterial*>(esp->material) : nullptr;
				if (emat) {
					const auto& b = a_geom->worldBound;
					const float dx = b.center.x - g_camX, dy = b.center.y - g_camY, dz = b.center.z - g_camZ;
					const float dist = std::sqrt(dx * dx + dy * dy + dz * dz) - b.radius;
					const float need = a_forceNeed > 0 ? a_forceNeed : (dist <= 1.0f || b.radius <= 0.0f) ? 1.0e6f : 2.0f * b.radius / dist * g_pixelsPerUnit;
					for (const auto& t : { emat->sourceTexture, emat->greyscaleTexture }) {
						if (t) {
							OnSeen(t.get(), need, false);
						}
					}
				}
				return;
			}
			float      need = a_forceNeed;
			const bool skinned = a_geom->GetGeometryRuntimeData().skinInstance != nullptr;
			// Figuren (geskinnt: Koerper, Haare, Kleidung) nie verkleinern: ihre Huelle ist oft veraltet (Animation bewegt
			// die Figur, die Huelle bleibt am Ausgangspunkt - besonders bei sitzenden NPCs). Snilf in Rifton: Haare galten
			// als 9 px gross und wurden verkleinert -> flaechig blaue Haare (1.0.4). Volle Groesse auch fuer Stufe 3 merken.
			// Mit bStreamClothing/bStreamCharacters zaehlt statt der Huelle die Position der Figur selbst (Wurzelknoten der
			// Referenz, bewegt sich mit); welche Texturen dann wirklich verkleinert werden duerfen, entscheidet OnSeen je Pfad.
			if (need <= 0 && skinned) {
				need = 1.0e6f;
				if (Config::textureStream.streamClothing || Config::textureStream.streamCharacters) {
					if (const auto anchor = FigureAnchor(a_geom)) {
						const auto& p = anchor->world.translate;
						const float radius = std::clamp(a_geom->worldBound.radius, 48.0f, 512.0f);
						const float dx = p.x - g_camX, dy = p.y - g_camY, dz = p.z + 64.0f - g_camZ;  // Mitte einer Figur statt Fuesse
						const float dist = std::sqrt(dx * dx + dy * dy + dz * dz) - radius;
						need = dist <= 1.0f ? 1.0e6f : 2.0f * radius / dist * g_pixelsPerUnit;
					}
				}
			}
			if (need <= 0) {
				const auto& b = a_geom->worldBound;
				const float dx = b.center.x - g_camX, dy = b.center.y - g_camY, dz = b.center.z - g_camZ;
				const float dist = std::sqrt(dx * dx + dy * dy + dz * dz) - b.radius;
				// Huelle noch nicht berechnet (Radius 0, frisch geladen): Bedarf unbekannt -> nicht als winzig werten
				need = (dist <= 1.0f || b.radius <= 0.0f) ? 1.0e6f : 2.0f * b.radius / dist * g_pixelsPerUnit;
			}
			RE::NiSourceTexture* textures[kMaxTextures]{};
			const int            n = SafeGather(material, textures);
			for (int i = 0; i < n; ++i) {
				if (textures[i]) {
					OnSeen(textures[i], need, skinned);
				}
			}
		}

		void Visit(RE::NiAVObject* a_obj, std::vector<RE::NiPointer<RE::NiAVObject>>& a_stack, float a_forceNeed)
		{
			if (const auto node = a_obj->AsNode()) {
				for (const auto& child : node->GetChildren()) {
					if (child) {
						a_stack.push_back(child);
					}
				}
			} else if (const auto geom = a_obj->AsGeometry()) {
				VisitGeometry(geom, a_forceNeed);
			}
		}

		void UpdateCamera()
		{
			if (const auto camera = RE::PlayerCamera::GetSingleton(); camera && camera->cameraRoot) {
				const auto& pos = camera->cameraRoot->world.translate;
				g_camX = pos.x;
				g_camY = pos.y;
				g_camZ = pos.z;
			}
			float tanHalf = 0.6f;
			if (const auto cam = RE::Main::WorldRootCamera()) {
				const float top = cam->GetRuntimeData2().viewFrustum.fTop;
				if (top > 0.01f && top < 5.0f) {
					tanHalf = top;
				}
			}
			float screenH = 1200.0f;
			if (const auto state = RE::BSGraphics::State::GetSingleton(); state && state->screenHeight > 0) {
				screenH = static_cast<float>(state->screenHeight);
			}
			g_pixelsPerUnit = screenH / (2.0f * tanHalf);
		}

		// ---------------- Diagnose: Texturen der Objekte unter dem Fadenkreuz (Menue-Knopf) ----------------

		std::atomic<bool> g_probeCenter{ false };

		void ProbeCenter()
		{
			const auto root = RE::Main::WorldRootNode();
			const auto cam = RE::Main::WorldRootCamera();
			if (!root || !cam) {
				logger::info("[TextureStream] screen center: no world/camera");
				return;
			}
			// Sichtstrahl der Kamera (NiCamera: erste Spalte der Drehung = Blickrichtung)
			const auto& cw = cam->world;
			const float px = cw.translate.x, py = cw.translate.y, pz = cw.translate.z;
			float       fx = cw.rotate.entry[0][0], fy = cw.rotate.entry[1][0], fz = cw.rotate.entry[2][0];
			const float fl = std::sqrt(fx * fx + fy * fy + fz * fz);
			if (fl < 1e-4f) {
				logger::info("[TextureStream] screen center: no view direction");
				return;
			}
			fx /= fl, fy /= fl, fz /= fl;
			struct Hit
			{
				RE::BSGeometry* geom;
				float           dist;
				float           need;
			};
			std::vector<Hit>            hits;
			std::vector<RE::NiAVObject*> stack{ root };
			std::uint32_t                visited = 0;
			while (!stack.empty()) {
				const auto obj = stack.back();
				stack.pop_back();
				if (!obj || obj->GetFlags().any(RE::NiAVObject::Flag::kHidden)) {
					continue;
				}
				++visited;
				const auto& b = obj->worldBound;
				const float dx = b.center.x - px, dy = b.center.y - py, dz = b.center.z - pz;
				const float t = dx * fx + dy * fy + dz * fz;
				const float centerDist2 = dx * dx + dy * dy + dz * dz;
				const bool  onRay = b.radius > 0.0f && t >= -b.radius && centerDist2 - t * t <= b.radius * b.radius;
				const float centerDist = std::sqrt(centerDist2);
				// Knoten-Huellen sind nicht immer aktuell (Wurzel) -> alle Knoten durchgehen, nur Geometrie pruefen
				if (const auto node = obj->AsNode()) {
					for (const auto& child : node->GetChildren()) {
						if (child) {
							stack.push_back(child.get());
						}
					}
				} else if (const auto geom = obj->AsGeometry(); geom && onRay && b.radius < 5000.0f) {
					// nur Objekte mit normalem Material (keine Partikel/Nebel/Himmel)
					const auto gp = geom->GetGeometryRuntimeData().shaderProperty.get();
					if (!gp || !netimmerse_cast<RE::BSLightingShaderProperty*>(gp)) {
						continue;
					}
					// Entfernung, ab der der Sichtstrahl die Huelle betritt (grosse Gelaende-/LOD-Bloecke nicht vorne einsortieren)
					const float dist = std::max(0.0f, t - std::sqrt(std::max(0.0f, b.radius * b.radius - (centerDist2 - t * t))));
					const float surf = std::max(0.0f, centerDist - b.radius);
					hits.push_back({ geom, dist, surf <= 1.0f ? 1.0e6f : 2.0f * b.radius / surf * g_pixelsPerUnit });
				}
			}
			std::ranges::sort(hits, [](const Hit& a, const Hit& b) { return a.dist < b.dist; });
			logger::info("[TextureStream] screen center: {} objects under the crosshair (nearest first, {} nodes checked), streaming {}", hits.size(), visited, Active() ? "ON" : "OFF");
			for (std::size_t i = 0; i < hits.size(); ++i) {
				const auto geom = hits[i].geom;
				const auto prop = geom->GetGeometryRuntimeData().shaderProperty.get();
				const auto lsp = prop ? netimmerse_cast<RE::BSLightingShaderProperty*>(prop) : nullptr;
				const auto material = lsp ? static_cast<RE::BSLightingShaderMaterialBase*>(lsp->material) : nullptr;
				logger::info("[TextureStream]  #{} '{}' distance {:.0f} | radius {:.0f} | ~{:.0f} px | material {}", i + 1, geom->name.c_str() ? geom->name.c_str() : "",
					hits[i].dist, geom->worldBound.radius, hits[i].need, material ? static_cast<int>(material->GetFeature()) : -1);
				if (!material) {
					continue;
				}
				RE::NiSourceTexture* textures[kMaxTextures]{};
				const int            n = SafeGather(material, textures);
				for (int t = 0; t < n; ++t) {
					const auto src = textures[t];
					const auto r = src ? src->rendererTexture : nullptr;
					if (!r || !r->texture) {
						continue;
					}
					W::D3D11_TEXTURE2D_DESC d{};
					const bool hasDesc = ReadDesc(r->texture, d);
					std::string extra = "not managed";
					if (const auto it = g_tex.find(r); it != g_tex.end()) {
						const auto& st = it->second;
						extra = std::format("original {}x{} ({} mips) | now {}x{} | need {:.0f} px | {}{}", st.fullW, st.fullH, st.fullMips, st.curW, st.curH,
							st.passNeed, st.eligible ? "downscalable" : "not downscalable", st.path != NormalizePath(src->name.c_str()) ? " | PATH DIFFERS: " + st.path : "");
					}
					std::uint32_t remembered = 0;
					{
						std::scoped_lock lock(g_sizeLock);
						if (const auto it = g_loadEdge.find(NormalizePath(src->name.c_str())); it != g_loadEdge.end()) {
							remembered = it->second;
						}
					}
					logger::info("[TextureStream]     [{}] {} | D3D {}x{} {} mips format {} | remembered {} | {}", t, src->name.c_str() ? src->name.c_str() : "",
						hasDesc ? d.width : 0, hasDesc ? d.height : 0, hasDesc ? d.mipLevels : 0, hasDesc ? static_cast<int>(d.format) : -1, remembered, extra);
				}
			}
		}

		void PassEnd()
		{
			const auto now = Clock::now();
			const bool active = Active();
			const bool pressure = Pressure();
			// VRAM laeuft schon ueber oder deutlich ueber der Schwelle: nicht erst drei Durchlaeufe abwarten
			const double freeMB = FreeMB();
			const bool   heavy = pressure && ((g_procShared.load(std::memory_order_relaxed) >= kSharedPressure && SharedRising(10s)) ||
			                                  (freeMB >= 0.0 && freeMB <= Config::textureStream.reserveMB / 2.0));
			// Kandidaten erst sammeln: im Budget-Modus die mit der groessten Ersparnis zuerst verkleinern
			struct Candidate
			{
				DownJob       job;
				std::uint64_t saving;
				float         ratio;  // benoetigt / aktuell - kleiner = weiter weg / weniger sichtbar
			};
			std::vector<Candidate> candidates;
			// VRAM wieder auffuellen (Budget-Modus, deutlich unter der Schwelle): verkleinerte, gerade gesehene Texturen
			struct RefillCandidate
			{
				RE::BSGraphics::Texture* r;
				TexState*                st;
				float                    priority;  // benoetigt / aktuell - die am staerksten gebrauchten zuerst
				std::uint64_t            bytes;     // zusaetzlicher VRAM bei voller Groesse
			};
			std::vector<RefillCandidate> refill;
			const auto&                  cfg = Config::textureStream;
			const float                  pct = g_vramPct.load(std::memory_order_relaxed);
			if (pressure) {
				g_lastPressure = now;
				g_lastPressureTicks.store(now.time_since_epoch().count(), std::memory_order_relaxed);
			}
			const bool calm = now - g_lastPressure >= kRefillCalm && now - g_lastLoad >= kRefillCalm;
			const bool wantRefill = active && cfg.budgetMode && cfg.refill && calm && pct >= 0.0f && freeMB >= cfg.reserveMB + cfg.refillGapMB &&
			                        !SharedRising(30s);
			// Debug-Schalter fuer ausgenommene Texturarten geaendert: Eignung neu bestimmen. Wieder ausgenommene Pfade nicht
			// mehr gemerkt verkleinert laden (die Lade-Threads pruefen die Ausschlussliste nicht)
			if (const auto include = g_debugInclude.load(std::memory_order_relaxed); include != g_appliedInclude) {
				const bool narrowed = (g_appliedInclude & ~include) != 0;
				g_appliedInclude = include;
				std::uint32_t changed = 0;
				for (auto& [r, st] : g_tex) {
					const bool e = st.eligibleBase && !Excluded(st.path);
					changed += e != st.eligible;
					st.eligible = e;
				}
				if (narrowed) {
					std::scoped_lock lock(g_sizeLock);
					g_sizesDirty |= std::erase_if(g_loadEdge, [](const auto& a_e) { return Excluded(a_e.first); }) > 0;
					std::erase_if(g_capLoadEdge, [](const auto& a_e) { return Excluded(a_e.first); });
				}
				logger::info("[TextureStream] debug: included texture types 0x{:X} - {} textures changed eligibility", include, changed);
			}
			g_reducedCount = 0;
			for (auto it = g_tex.begin(); it != g_tex.end(); ++it) {
				auto&      st = it->second;
				const auto r = it->first;
				const bool seen = st.passId == g_passId;
				// per Debug-Schalter wieder ausgenommen, aber noch verkleinert: voll laden
				if (!st.eligible && st.eligibleBase && !st.busy && st.hold && st.probe == Probe::kOk && st.CurEdge() < st.LimitEdge()) {
					QueueReload(st, r, st.LimitEdge(), 1.0f);
					continue;
				}
				if (st.Reduced()) {
					++g_reducedCount;
				}
				// Benoetigte Groesse immer lernen (Stufe 3 wendet sie beim Laden nur bei Druck an)
				if (seen && st.eligible && (st.probe == Probe::kOk || st.probe == Probe::kNone)) {
					// Nur bei Aenderung melden (Sperre + Pfad-Hash, konkurriert beim Laden mit den Lade-Threads)
					if (const auto edge = SafeLoadEdge(st, NeededEdge(st, st.passNeed)); edge != st.remembered) {
						RememberEdge(st.path, edge);
						st.remembered = edge;
					}
					if (g_userCap && st.FullEdge() > g_userCap && (st.probe == Probe::kOk || !st.Reduced())) {
						RememberCapEdge(st.path, g_userCap, SafeLoadEdge(st, g_userCap));
					}
				}
				if (wantRefill && seen && st.eligible && !st.busy && st.hold && st.probe == Probe::kOk && st.Reduced()) {
					refill.push_back({ r, &st, st.passNeed / static_cast<float>(st.CurEdge()),
						ChainBytes(st.fi, st.fullW, st.fullH, st.fullMips) - ChainBytes(st.fi, st.curW, st.curH, st.curMips) });
				}
				if (st.eligible && !st.busy) {
					if (st.Reduced() && st.hold && st.probe == Probe::kOk && (!active || (seen && WantedEdge(st, st.passNeed / UpMargin()) > st.CurEdge()))) {
						QueueReload(st, r, active ? UpTarget(WantedEdge(st, st.passNeed), st.LimitEdge()) : st.LimitEdge(),
							active ? st.passNeed / static_cast<float>(std::max(1u, st.CurEdge())) : 1.0f);
					} else if (st.Reduced() && st.hold && st.probe == Probe::kNone) {
						// verkleinert, aber Datei nie geprueft: ohne Pruefung wird nie wieder voll geladen (1.0.48: Obergrenze
						// verkleinerte ungeprueft, nach "unbegrenzt" blieben nahe Boeden in Weisslauf auf 1K)
						QueueProbe(st, r);
					} else if (st.ours && st.hold && st.probe == Probe::kNone) {
						// von uns verkleinert geladen, Pruefung aber verloren (Zustand neu aufgebaut, waehrend ein Auftrag lief):
						// ohne Originalgroesse gilt sie sonst als voll und wird nie wieder groesser
						QueueProbe(st, r);
					} else if (active && seen && g_userCap && st.CurEdge() > g_userCap && st.hold && st.probe == Probe::kNone) {
						QueueProbe(st, r);  // Obergrenze erst nach der Datei-Pruefung (sonst kein Weg zurueck)
					} else if (active && seen && g_userCap && st.CurEdge() > g_userCap && st.hold && st.probe == Probe::kOk &&
					           !(st.isCharacter ? !cfg.streamCharacters : (st.skinPass == g_passId && !cfg.streamClothing))) {
						// Obergrenze aus dem Menue: sofort, unabhaengig vom VRAM
						st.busy = true;
						const std::uint32_t w = std::max(1u, st.curW * g_userCap / st.CurEdge()), h = std::max(1u, st.curH * g_userCap / st.CurEdge());
						candidates.push_back({ { r, st.hold, g_userCap, true }, ChainBytes(st.fi, st.curW, st.curH, st.curMips) - ChainBytes(st.fi, w, h, st.curMips), 0.0f });
					} else if (active && seen && pressure) {
						const auto want = WantedEdge(st, st.passNeed);
						if (want * 2 <= st.CurEdge() && now - st.lastReload >= kCooldown) {
							if (st.probe == Probe::kNone) {
								QueueProbe(st, r);
							} else if (st.probe == Probe::kOk && st.hold) {
								st.lowTarget = st.lowPasses == 0 ? want : std::max(st.lowTarget, want);
								if (++st.lowPasses >= (heavy ? 1 : kLowPasses)) {
									st.lowPasses = 0;
									st.busy = true;
									const std::uint32_t edge = st.lowTarget;
									const std::uint32_t w = std::max(1u, st.curW * edge / st.CurEdge()), h = std::max(1u, st.curH * edge / st.CurEdge());
									candidates.push_back({ { r, st.hold, edge }, ChainBytes(st.fi, st.curW, st.curH, st.curMips) - ChainBytes(st.fi, w, h, st.curMips),
										st.passNeed / static_cast<float>(st.CurEdge()) });
								}
							}
						} else {
							st.lowPasses = 0;
						}
					}
				}
			}
			// Auffuellen: so viel, wie bis zur Mitte zwischen Auffuell- und Verkleinerungsschwelle passt. Ohne Tempolimit -
			// Streaming liest nur, das nutzt eine SSD nicht ab; der Hintergrund-Thread arbeitet die Auftraege nacheinander ab.
			if (!refill.empty()) {
				const double budget = static_cast<double>(g_vramBudget.load(std::memory_order_relaxed));
				const double usage = static_cast<double>(g_vramUsage.load(std::memory_order_relaxed));
				// Ziel unterhalb der Ueberlauf-Grenze (Schwelle - Abstand/2), damit Auffuellen nicht selbst Knappheit ausloest
				double room = budget - usage - (cfg.reserveMB + cfg.refillGapMB * 0.75) * 1048576.0 - static_cast<double>(g_inflightUp);
				room = std::min(room, static_cast<double>(kRefillPerPass));
				std::ranges::sort(refill, [](const RefillCandidate& a, const RefillCandidate& b) { return a.priority > b.priority; });
				for (const auto& c : refill) {
					if (room < static_cast<double>(c.bytes)) {
						break;
					}
					if (!c.st->busy) {
						QueueReload(*c.st, c.r, c.st->LimitEdge(), std::min(c.priority, 3.9f));
						room -= static_cast<double>(c.bytes);
						++g_stats.refills;
						g_lastRefill = now;
					}
				}
			}
			for (auto it = g_tex.begin(); it != g_tex.end();) {
				auto& st = it->second;
				// Halten nur fuer laufende Auftraege; sonst nur fuer die Dauer eines Durchlaufs (OnSeen setzt es neu).
				// Lange gehaltene Verweise ueberlebten den Abbau der Welt -> Heap-Beschaedigung (0.19.0).
				if (st.hold && !st.busy) {
					st.hold.reset();
				}
				if (!st.hold && !st.busy && now - st.lastSeen > 120s) {
					it = g_tex.erase(it);
				} else {
					++it;
				}
			}
			// Zuerst, was am wenigsten gebraucht wird (weit weg / hinter der Kamera), bei Gleichstand die groessere Ersparnis -
			// gleiche Ersparnis, aber sichtbare Stellen bleiben laenger scharf
			std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) {
				if (std::abs(a.ratio - b.ratio) > 0.01f) {
					return a.ratio < b.ratio;
				}
				return a.saving > b.saving;
			});
			for (auto& c : candidates) {
				g_down.push_back(std::move(c.job));
			}
		}

		// ---------------- Inventar-/Handels-Vorschau: gezeigte Modelle sofort in voller Groesse ----------------

		void PreviewTick()
		{
			std::scoped_lock state(g_stateLock);
			g_sightNow = Clock::now();
			ApplyResults();
			const auto ui = RE::UI::GetSingleton();
			if (!ui) {
				return;
			}
			// Ladebildschirm: das 3D-Modell (MistMenu) teilt Texturdateien mit Figuren/Objekten der Welt - verkleinert wegen
			// eines fernen Objekts zeigte es z. B. fast schwarze Baerte (Test 13.10.). Wie im Inventar: alle seine Texturen voll.
			if (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
				if (const auto mist = ui->GetMenu<RE::MistMenu>()) {
					if (const auto& model = mist->GetRuntimeData().loadScreenModel) {
						std::vector<RE::NiPointer<RE::NiAVObject>> stack;
						stack.emplace_back(model.get());
						std::uint32_t guard = 0;
						while (!stack.empty() && ++guard < 20000) {
							const auto obj = std::move(stack.back());
							stack.pop_back();
							if (obj) {
								Visit(obj.get(), stack, 1.0e6f);
							}
						}
					}
				}
				return;
			}
			static constexpr std::array kPreviewMenus{ RE::InventoryMenu::MENU_NAME, RE::ContainerMenu::MENU_NAME, RE::BarterMenu::MENU_NAME,
				RE::GiftMenu::MENU_NAME, RE::CraftingMenu::MENU_NAME, RE::MagicMenu::MENU_NAME };
			if (std::ranges::none_of(kPreviewMenus, [&](const auto& a_name) { return ui->IsMenuOpen(a_name); })) {
				return;
			}
			const auto mgr = RE::Inventory3DManager::GetSingleton();
			if (!mgr) {
				return;
			}
			std::vector<RE::NiPointer<RE::NiAVObject>> stack;
#ifdef SPS_VR
			// VR: Eintraege 0x48 statt 0x20 Bytes (Drehung je Vorschau) - die flache Sicht las Muell als spModel (Absturz in IncRefCount)
			for (const auto& model : mgr->GetVRRuntimeData().loadedModels) {
#else
			for (const auto& model : mgr->GetRuntimeData().loadedModels) {
#endif
				if (model.spModel) {
					stack.push_back(model.spModel);
				}
			}
			std::uint32_t guard = 0;
			while (!stack.empty() && ++guard < 20000) {
				const auto obj = std::move(stack.back());
				stack.pop_back();
				if (obj) {
					Visit(obj.get(), stack, 1.0e6f);
				}
			}
		}


		// ---------------- Diagnose: wer legt Dateitexturen an? (ID3D11Device::CreateTexture2D, vtable-Index 5) ----------------
		// Stufe 3 griff nie (unsere Lade-Hooks liefen 0x) -> echten Ladeweg im Spiel messen: Aufrufkette in SkyrimSE.exe
		// fuer Texturen mit Mip-Kette und Anfangsdaten (= aus Dateien) zaehlen.
		extern "C" __declspec(dllimport) unsigned short __stdcall RtlCaptureStackBackTrace(unsigned long, unsigned long, void**, unsigned long*);

		using CreateTex2DFn = std::int32_t (*)(W::ID3D11Device*, const W::D3D11_TEXTURE2D_DESC*, const W::D3D11_SUBRESOURCE_DATA*, W::ID3D11Texture2D**);
		CreateTex2DFn                                  g_origCreateTex2D = nullptr;
		std::mutex                                     g_chainLock;
		std::unordered_map<std::string, std::uint32_t> g_chains;

		std::int32_t ProbeCreateTex2D(W::ID3D11Device* a_self, const W::D3D11_TEXTURE2D_DESC* a_desc, const W::D3D11_SUBRESOURCE_DATA* a_init, W::ID3D11Texture2D** a_out)
		{
			if (Config::analysis.load(std::memory_order_relaxed) && a_desc && a_init && a_desc->mipLevels > 1 && a_desc->width >= 256) {
				void*               frames[32]{};
				const auto          n = RtlCaptureStackBackTrace(1, 32, frames, nullptr);
				const std::uintptr_t base = REL::Module::get().base();
				std::string          key;
				int                  found = 0;
				for (unsigned i = 0; i < n && found < 5; ++i) {
					const auto a = reinterpret_cast<std::uintptr_t>(frames[i]);
					if (a >= base && a - base < 0x4000000) {
						key += std::format("{}{:X}", found ? ">" : "", a - base);
						++found;
					}
				}
				if (key.empty()) {
					key = "(not from SkyrimSE.exe)";
				}
				std::scoped_lock lock(g_chainLock);
				++g_chains[key];
			}
			return g_origCreateTex2D(a_self, a_desc, a_init, a_out);
		}

		void ReportChains()
		{
			std::vector<std::pair<std::string, std::uint32_t>> list;
			{
				std::scoped_lock lock(g_chainLock);
				list.assign(g_chains.begin(), g_chains.end());
				g_chains.clear();
			}
			if (list.empty()) {
				return;
			}
			std::ranges::sort(list, [](const auto& a, const auto& b) { return a.second > b.second; });
			static const REL::Offset2ID offset2id;
			const auto                  name = [&](std::uintptr_t a_rva) {
				auto it = std::upper_bound(offset2id.begin(), offset2id.end(), a_rva, [](std::uintptr_t a_off, const auto& a_map) { return a_off < a_map.offset; });
				if (it == offset2id.begin()) {
					return std::format("0x{:X}", a_rva);
				}
				--it;
				return std::format("{}+0x{:X}", it->id, a_rva - it->offset);
			};
			logger::info("[TextureStream] load path diagnostics: file textures by call chain (SkyrimSE.exe, ID+offset):");
			for (std::size_t i = 0; i < list.size() && i < 8; ++i) {
				std::string chain;
				std::size_t pos = 0;
				const auto& k = list[i].first;
				while (pos < k.size() && k[0] != '(') {
					const auto end = k.find('>', pos);
					const auto rva = std::strtoull(k.substr(pos, end - pos).c_str(), nullptr, 16);
					chain += (chain.empty() ? "" : " <- ") + name(rva);
					if (end == std::string::npos) {
						break;
					}
					pos = end + 1;
				}
				logger::info("[TextureStream]   {:5}x  {}", list[i].second, chain.empty() ? k : chain);
			}
		}

		void ReportCompact()
		{
			std::uint32_t reduced = 0, capped = 0;
			double        savedMB = 0, cappedMB = 0;
			for (const auto& [r, st] : g_tex) {
				const bool red = st.Reduced(), cap = st.CapReduced();
				if (red || cap) {
					const double mb = (ChainBytes(st.fi, st.fullW, st.fullH, st.fullMips) - ChainBytes(st.fi, st.curW, st.curH, st.curMips)) / 1048576.0;
					++reduced;
					savedMB += mb;
					if (cap) {
						++capped;
						cappedMB += mb;
					}
				}
			}
			const auto& s = g_stats;
			const auto  capText = g_userCap ? std::format(" (by max. size {}: {}, {:.0f} MB)", g_userCap, capped, cappedMB) : std::string{};
			logger::info("[TextureStream] VRAM {:.1f}/{:.1f} GB ({:.0f} %, DXGI {:.1f} GB, paged out {:.0f} MB) | downscaled {} textures, {:.0f} MB saved{} | last minute: "
						 "downscaled {} (skipped {}), reloaded {} ({:.0f} MB), ping-pong {}, refilled {}, loaded reduced {}, from RAM {}, load errors {}, recognized after reset {}",
				g_vramUsage.load() / 1073741824.0, g_vramBudget.load() / 1073741824.0, std::max(0.0f, g_vramPct.load()), g_dxgiUsage.load() / 1073741824.0,
				g_procShared.load() / 1048576.0, reduced,
				savedMB, capText, s.downs, s.downsSkipped, s.ups, s.upMB, s.pingPong, s.refills, g_loadedReduced.exchange(0), g_cacheHits.exchange(0), s.upFails, s.recognized);
			g_cacheMisses.exchange(0);
			g_diagCreate.exchange(0);
			g_diagDDS.exchange(0);
			g_diagNoSrc.exchange(0);
			g_diagOff.exchange(0);
			g_diagMiss.exchange(0);
			g_diagPreset.exchange(0);
			{
				std::scoped_lock missLock(g_missLock);
				g_missSamples.clear();
			}
			if (g_stats.renderLockBusy > 0) {
				logger::info("[TextureStream] render lock busy in {} frames - swaps waited for the next frame", g_stats.renderLockBusy);
			}
			g_stats = {};
		}

		void Report()
		{
			ReportChains();
			std::uint32_t managed = 0, eligible = 0, reduced = 0, probeBad = 0;
			double        fullMB = 0, curMB = 0;
			for (const auto& [r, st] : g_tex) {
				++managed;
				if (st.eligible) {
					++eligible;
				}
				if (st.probe == Probe::kBad) {
					++probeBad;
				}
				if (st.Reduced()) {
					++reduced;
					fullMB += ChainBytes(st.fi, st.fullW, st.fullH, st.fullMips) / 1048576.0;
					curMB += ChainBytes(st.fi, st.curW, st.curH, st.curMips) / 1048576.0;
				}
			}
			std::size_t queued = 0;
			{
				std::scoped_lock lock(g_qLock);
				queued = g_jobs.size();
			}
			const auto& s = g_stats;
			logger::info("[TextureStream] {} | textures {} (downscalable {}, file mismatch {}) | downscaled {} -> {:.0f} MB instead of {:.0f} MB = {:.0f} MB saved",
				Active() ? "ON" : "OFF", managed, eligible, probeBad, reduced, curMB, fullMB, fullMB - curMB);
			// Figuren (geskinnt): wie viel VRAM steckt darin (ohne bStreamClothing/bStreamCharacters immer voll)? (aktueller und letzter Durchlauf)
			{
				std::uint32_t nChar = 0, nOther = 0, nBig = 0;
				double        mbChar = 0, mbOther = 0, mbBig = 0, mbAll = 0;
				for (const auto& [r, st] : g_tex) {
					const double mb = ChainBytes(st.fi, st.curW, st.curH, st.curMips) / 1048576.0;
					mbAll += mb;
					if (st.skinPass == 0 || st.skinPass + 1 < g_passId) {
						continue;
					}
					if (st.path.starts_with("textures\\actors\\character\\")) {
						++nChar;
						mbChar += mb;
					} else {
						++nOther;
						mbOther += mb;
					}
					if (st.CurEdge() >= 4096) {
						++nBig;
						mbBig += mb;
					}
				}
				logger::info("[TextureStream]   figures (skinned, current size): {} textures, {:.0f} MB of {:.0f} MB seen | body/face/hair {} ({:.0f} MB), armor/clothing/other {} ({:.0f} MB) | 4K+ {} ({:.0f} MB)",
					nChar + nOther, mbChar + mbOther, mbAll, nChar, mbChar, nOther, mbOther, nBig, mbBig);
			}
			logger::info("[TextureStream]   10 s: downscaled {} (skipped {}) | reloaded {} ({:.0f} MB, avg {:.0f} ms) | load errors {} | expired in queue {} | ping-pong {} | refilled {} | queue {} | passes {} (avg {:.0f} frames, {:.0f} nodes, {:.2f} ms total, end of pass avg {:.2f} ms max {:.2f} ms, {} textures)",
				s.downs, s.downsSkipped, s.ups, s.upMB, s.ups ? s.upMs / s.ups : 0.0, s.upFails, s.upExpired, s.pingPong, s.refills, queued, s.passes, s.passes ? double(s.passFrames) / s.passes : 0.0,
				s.passes ? double(s.passNodes) / s.passes : 0.0, s.passes ? s.passMs / s.passes : 0.0, s.passes ? s.passEndMs / s.passes : 0.0, s.passEndMaxMs, g_tex.size());
			std::size_t remembered = 0;
			{
				std::scoped_lock lock(g_sizeLock);
				remembered = g_loadEdge.size();
			}
			logger::info("[TextureStream]   VRAM {:.1f} / {:.1f} GB ({:.0f} %, DXGI {:.1f} GB, paged out {:.0f} MB) | budget mode {} keep {:.0f} MB free -> {}",
				g_vramUsage.load() / 1073741824.0, g_vramBudget.load() / 1073741824.0, std::max(0.0f, g_vramPct.load()), g_dxgiUsage.load() / 1073741824.0,
				g_procShared.load() / 1048576.0, Config::textureStream.budgetMode ? "ON" : "OFF", Config::textureStream.reserveMB,
				Pressure() ? "downscaling" : "enough room");
			{
				std::scoped_lock lock(g_cacheLock);
				CacheTrim(CacheLimit());  // Regler im Menue verkleinert
				logger::info("[TextureStream]   RAM buffer {:.0f} / {:.0f} MB, {} textures | from RAM {} | from disk {}", g_cacheBytes / 1048576.0,
					Config::textureStream.ramCacheMB, g_cache.size(), g_cacheHits.exchange(0), g_cacheMisses.exchange(0));
			}
			logger::info("[TextureStream]   stage 3: {} | loaded reduced {} | remembered sizes {}", Config::textureStream.loadReduced ? "ON" : "OFF",
				g_loadedReduced.exchange(0), remembered);
			if (Config::analysis.load(std::memory_order_relaxed))
			logger::info("[TextureStream]   stage 3 diagnostics: load calls {} | DDS {} | no texture {} | off/no pressure {} | path unknown {} | maxsize from other mod {} (last {})", g_diagCreate.exchange(0),
				g_diagDDS.exchange(0), g_diagNoSrc.exchange(0), g_diagOff.exchange(0), g_diagMiss.exchange(0), g_diagPreset.exchange(0), g_diagPresetValue.load());
			{
				std::scoped_lock missLock(g_missLock);
				for (const auto& m : g_missSamples) {
					logger::info("[TextureStream]     unknown: {}", m);
				}
				g_missSamples.clear();
			}
			if (g_stats.renderLockBusy > 0) {
				logger::info("[TextureStream] render lock busy in {} frames - swaps waited for the next frame", g_stats.renderLockBusy);
			}
			g_stats = {};
		}
	}

	void ReleaseHolds()
	{
		// Nach dem Ladebildschirm: Verweise aus der Ladebildschirm-Vorschau nicht bis zum naechsten Durchlauf halten
		std::scoped_lock state(g_stateLock);
		for (auto& [r, st] : g_tex) {
			if (st.hold && !st.busy) {
				st.hold.reset();
			}
		}
	}

	void Reset(const char* a_reason)
	{
		std::scoped_lock state(g_stateLock);
		std::size_t jobs = 0;
		{
			std::scoped_lock lock(g_qLock);
			jobs = g_jobs.size();
			g_jobs.clear();  // laufende Ergebnisse finden danach keinen Eintrag mehr und geben ihre Texturen frei
		}
		const auto held = std::ranges::count_if(g_tex, [](const auto& a_e) { return static_cast<bool>(a_e.second.hold); });
		g_stack.clear();
		g_passActive = false;
		g_down.clear();
		g_tex.clear();
		g_reducedCount = 0;
		g_lastLoad = Clock::now();
		g_lastLoadTicks.store(g_lastLoad.time_since_epoch().count(), std::memory_order_relaxed);
		g_inflightUp = 0;
		g_upSettle.clear();
		g_resetGen.fetch_add(1, std::memory_order_relaxed);
		logger::info("[TextureStream] Reset ({}):{} held textures and pass released, {} jobs discarded", a_reason, held, jobs);
	}

	namespace
	{
		std::atomic<bool> g_otherDownscaler{ false };

		bool BlockedByOtherDownscaler() noexcept
		{
			return g_otherDownscaler.load(std::memory_order_relaxed) && !Config::textureStream.allowWithDownscaler;
		}
	}

	bool OtherDownscalerLoaded() noexcept
	{
		return g_otherDownscaler;
	}

	bool OtherDownscalerBlocks() noexcept { return BlockedByOtherDownscaler(); }

	void DetectOtherDownscaler()
	{
		const bool found = REX::W32::GetModuleHandleW(L"TextureDownscaler.dll") != nullptr;
		if (found == g_otherDownscaler.exchange(found)) {
			return;  // schon gemeldet
		}
		if (found) {
			if (Config::textureStream.allowWithDownscaler) {
				logger::warn("TextureStream: Texture Downscaler (TextureDownscaler.dll) is loaded and streaming is allowed together with it "
							 "(bAllowWithTextureDownscaler) - if textures turn black, switch that off again.");
			} else {
				logger::warn("TextureStream: Texture Downscaler (TextureDownscaler.dll) is loaded - texture streaming stays off (black textures "
							 "were reported with both). Can be allowed in the SPS menu (bAllowWithTextureDownscaler).");
			}
		}
	}

	void InstallLate()
	{
		// Texture Downscaler (Nexus 187049) greift in denselben DDS-Lader ein und deckelt jede Textur fest: SPS kann
		// gedeckelte Texturen beim Naeherkommen nicht mehr voll laden, Nutzer meldeten Texturfehler mit beiden
		DetectOtherDownscaler();
		// BSShaderResourceManager-vtable Eintrag 0xD0 (Renderer-Textur aus NiSourceTexture anlegen; aufgerufen aus
		// AE ID 70716 / SE dieselbe Klasse, ebenfalls 0xD0 - offline geprueft) umbiegen. Nach anderen Mods (kDataLoaded):
		// eine dort schon eingetragene fremde Funktion bleibt drin und wird von uns aufgerufen.
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_BSShaderResourceManager[0] };
			VfuncHook::Write(vtbl, 0xD0 / 8, &CreateRenderData::thunk, CreateRenderData::func);
			logger::info("Hook installed: BSShaderResourceManager::CreateTexture (vtable 0xD0, previously 0x{:X}) - remember texture for DDS loader",
				reinterpret_cast<std::uintptr_t>(CreateRenderData::func));
			Features::Report("Load textures at remembered size", "Gleich in gemerkter Größe laden", LoadDDS::func != nullptr,
				LoadDDS::func ? "" : "DDS loader hook missing");
		}

		const auto renderer = RE::BSGraphics::Renderer::GetSingleton();
		const auto device = renderer ? renderer->GetRuntimeData().forwarder : nullptr;
		if (!device) {
			logger::warn("TextureStream: no device for load path diagnostics");
			return;
		}
		// VRAM-Abfrage schon vor dem ersten Spielstand bereit (Budget-Modus beim allerersten Laden)
		if (!g_device || !g_context) {
			g_device = device;
			g_context = renderer->GetRuntimeData().context;
			if (g_device && g_context && !g_adapter) {
				InitAdapter();
				UpdateVram();
			}
		}
		EnsureWorker();  // misst ab jetzt 1x/s den Grafikspeicher des Prozesses
		// Ladeweg-Diagnose (Aufrufstapel bei jeder Texturerstellung) nur mit [General] bAnalysis - kostet beim Laden Zeit
		if (!Config::analysis.load(std::memory_order_relaxed)) {
			return;
		}
		auto**        vtbl = *reinterpret_cast<void***>(device);
		std::uint32_t old = 0;
		if (REX::W32::VirtualProtect(&vtbl[5], sizeof(void*), 0x40, &old)) {
			g_origCreateTex2D = reinterpret_cast<CreateTex2DFn>(vtbl[5]);
			vtbl[5] = reinterpret_cast<void*>(&ProbeCreateTex2D);
			REX::W32::VirtualProtect(&vtbl[5], sizeof(void*), old, &old);
			logger::info("TextureStream: load path diagnostics active (CreateTexture2D)");
		}
	}

	void RequestCenterProbe()
	{
		g_probeCenter = true;
	}

	namespace
	{
		// VRAM-Spruenge messen (Main-Thread, alle 250 ms): Anstieg gegenueber dem Tiefstwert der letzten 3 s. Der Puffer
		// "Frei halten" sollte den groessten Sprung abfangen - daraus die Empfehlung im Menue.
		std::deque<std::pair<Clock::time_point, std::uint64_t>> g_vramHistory;
		double                                                  g_maxJumpMB = 0.0;
		Clock::duration                                         g_measuredPlay{};
		Clock::time_point                                       g_lastJumpSample{};

		void TrackVramJump(Clock::time_point a_now, bool a_loading) noexcept
		{
			const auto usage = g_vramUsage.load(std::memory_order_relaxed);
			if (a_loading || usage == 0) {
				g_vramHistory.clear();  // Ladebildschirm: Szene wird umgebaut, kein Spiel-Sprung
				g_lastJumpSample = {};
				return;
			}
			if (g_lastJumpSample != Clock::time_point{}) {
				g_measuredPlay += std::min<Clock::duration>(a_now - g_lastJumpSample, 1s);
			}
			g_lastJumpSample = a_now;
			try {
				g_vramHistory.emplace_back(a_now, usage);
			} catch (...) {
				return;
			}
			while (!g_vramHistory.empty() && a_now - g_vramHistory.front().first > 3s) {
				g_vramHistory.pop_front();
			}
			if (a_now - g_lastRefill < 6s) {
				return;  // eigenes Auffuellen, kein Bedarfssprung
			}
			std::uint64_t low = usage;
			for (const auto& [t, u] : g_vramHistory) {
				low = std::min(low, u);
			}
			g_maxJumpMB = std::max(g_maxJumpMB, static_cast<double>(usage - low) / 1048576.0);
		}
	}

	bool ReserveRecommendation(float& a_recommendMB, float& a_jumpMB)
	{
		std::scoped_lock state(g_stateLock);
		a_jumpMB = static_cast<float>(g_maxJumpMB);
		// groesster Sprung + 25 % Reserve, auf 256 MB aufgerundet; mindestens 512 MB, hoechstens 6 GB
		a_recommendMB = std::clamp(static_cast<float>(std::ceil(g_maxJumpMB * 1.25 / 256.0) * 256.0), 512.0f, 6144.0f);
		return g_measuredPlay >= 3min;
	}

	void SetDebugInclude(std::uint32_t a_mask) noexcept { g_debugInclude.store(a_mask, std::memory_order_relaxed); }
	std::uint32_t GetDebugInclude() noexcept { return g_debugInclude.load(std::memory_order_relaxed); }

	void GetLoadCounters(std::uint64_t& a_loaded, std::uint64_t& a_reduced) noexcept
	{
		a_loaded = g_totalLoaded.load(std::memory_order_relaxed);
		a_reduced = g_totalLoadedReduced.load(std::memory_order_relaxed);
	}

	bool StreamingActive() noexcept { return Active(); }

	void GetVram(std::uint64_t& a_usage, std::uint64_t& a_budget)
	{
		a_usage = g_vramUsage.load(std::memory_order_relaxed);
		a_budget = g_vramBudget.load(std::memory_order_relaxed);
	}

	void Install()
	{
		LoadSizes();
		// DDS-Lader (DirectXTK-Variante): AE ID 77533, SE 1.5.97 ID 75721 (per DDS-Magic + einzigem Aufrufer gefunden)
		LoadDDS::func = reinterpret_cast<decltype(LoadDDS::func)>(REL::Relocation<std::uintptr_t>{ REL::VariantID(75721, 77533, 0xDD2B60) }.address());  // VR-Offset per Code-Muster aus SE 1.5.97
		if (const auto err = DetourHelper::Attach(reinterpret_cast<void**>(&LoadDDS::func), reinterpret_cast<void*>(&LoadDDS::thunk)); err != 0) {
			logger::warn("TextureStream: Detours error {} at ID 77533 - stage 3 inactive", err);
			LoadDDS::func = nullptr;
			return;
		}
		g_fileTexTracking = true;
		logger::info("Hook installed: DDS loader (Detour) - load reduced; only textures straight from DDS files are streamed");
	}

	FrameActivity TakeFrameActivity()
	{
		std::scoped_lock state(g_stateLock);
		auto a = g_act;
		g_act = {};
		a.vramPct = g_vramPct.load(std::memory_order_relaxed);
		a.pagedMB = g_procShared.load(std::memory_order_relaxed) / 1048576.0;
		return a;
	}

	void OnFrame()
	{
		std::scoped_lock state(g_stateLock);
		struct OwnTime
		{
			Clock::time_point t0 = Clock::now();
			~OwnTime() { g_act.ms += std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }
		} ownTime;
		static Clock::time_point lastSave = Clock::now();
		if (Clock::now() - lastSave >= 300s) {
			lastSave = Clock::now();
			// Datei schreiben im Hintergrund-Thread (bis 1.0.57 im Hauptthread unter der Zustands-Sperre)
			if (g_workerStarted.load(std::memory_order_relaxed)) {
				g_saveRequested.store(true, std::memory_order_relaxed);
			} else {
				SaveSizes();
			}
		}
		static Clock::time_point lastReport = Clock::now();
		const auto&              cfg = Config::textureStream;
		const auto               now = Clock::now();
		g_userCap = Active() && cfg.maxEdge >= 256.0f ? static_cast<std::uint32_t>(cfg.maxEdge) : 0u;
		g_userCapLoad.store(g_userCap, std::memory_order_relaxed);

		if (!g_device || !g_context) {
			if (const auto renderer = RE::BSGraphics::Renderer::GetSingleton()) {
				g_device = renderer->GetRuntimeData().forwarder;
				g_context = renderer->GetRuntimeData().context;
			}
			if (!g_device || !g_context) {
				return;
			}
			if (!g_adapter) {
				InitAdapter();
			}
		}
		if (g_probeCenter.exchange(false)) {
			UpdateCamera();
			ProbeCenter();
		}
		static Clock::time_point lastVram{};
		if (now - lastVram >= 250ms) {
			lastVram = now;
			UpdateVram();
			MigrateLegacyThresholds();
			const auto ui0 = RE::UI::GetSingleton();
			TrackVramJump(now, !ui0 || ui0->IsMenuOpen(RE::LoadingMenu::MENU_NAME));
		}

		ApplyResults();

		// Ausfuehrlicher Bericht (und alle Diagnose) nur mit dem Analyse-Protokoll im Menue, sonst eine Zeile pro Minute
		const bool detailed = Config::analysis.load(std::memory_order_relaxed) || cfg.analysis;
		if (now - lastReport >= (detailed ? 10s : 60s)) {
			lastReport = now;
			if (detailed) {
				Report();
			} else {
				ReportCompact();
			}
		}

		const auto ui = RE::UI::GetSingleton();
		// RaceMenu: baut Kopf, Koerper und Hauttoenung der Spielfigur neu auf - dort nichts verkleinern
		if (!ui || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME)) {
			// Ladebildschirm: Szene wird umgebaut - Durchlauf verwerfen
			g_stack.clear();
			g_passActive = false;
			for (const auto& job : g_down) {
				if (const auto it = g_tex.find(job.r); it != g_tex.end()) {
					it->second.busy = false;
				}
			}
			g_down.clear();
			return;
		}

		// Verkleinern nach Datenmenge: hoechstens ~64 MB frei werdender Speicher pro Frame (mind. eine Textur),
		// und nicht, solange noch viel alter Speicher auf Freigabe wartet
		if (!Pressure() && !g_down.empty()) {
			std::erase_if(g_down, [](const DownJob& a_job) {
				if (a_job.cap) {
					return false;  // Obergrenze gilt immer
				}
				if (const auto it = g_tex.find(a_job.r); it != g_tex.end()) {
					it->second.busy = false;
				}
				return true;
			});
		}
		std::uint64_t freedThisFrame = 0;
		// Verkleinern kopiert am Immediate Context und tauscht Texturzeiger: nur mit der Render-Sperre, sonst naechster Frame
		std::optional<TryRenderLock> downLock;
		if (!g_down.empty()) {
			downLock.emplace();
		}
		if (downLock && !*downLock) {
			++g_stats.renderLockBusy;
		}
		for (int i = 0; downLock && *downLock && i < 8 && !g_down.empty() && g_deferred.size() < 64; ++i) {
			const auto job = std::move(g_down.front());
			g_down.pop_front();
			std::uint64_t freed = 0;
			Downscale(job, freed);
			freedThisFrame += freed;
			if (freed > 0) {
				g_recentFreed.emplace_back(now, freed);
				g_recentFreedBytes.fetch_add(freed, std::memory_order_relaxed);
			}
			if (freedThisFrame >= kReleaseBytesPerCall) {
				break;
			}
		}

		// Durchlauf in Zeitscheiben
		if (!g_passActive) {
			// Streaming aus und nichts mehr wiederherzustellen: kein Durchlauf (bis 1.0.45 lief er weiter)
			if (!Active() && g_reducedCount == 0) {
				return;
			}
			// Budget-Modus mit genug VRAM und nichts verkleinert: nur alle 5 s (Groessen lernen), sonst alle 0,5 s
			const bool idle = cfg.budgetMode && !Pressure() && g_reducedCount == 0;
			// Danach mindestens so lange Pause, wie der letzte Durchlauf dauerte: bei grossen Szenen reihte sich bis 1.0.58
			// Durchlauf an Durchlauf, das Zeitbudget (0,4 ms) lief jedes Frame (Tracy Markt 14.10.) - jetzt hoechstens jedes zweite
			if (now - g_passStart < (idle ? 5000ms : 500ms) || now - g_passEnd < g_lastPassDuration) {
				return;
			}
			const auto root = RE::Main::WorldRootNode();
			if (!root) {
				return;
			}
			g_passActive = true;
			g_passStart = now;
			g_passFrames = g_passNodes = 0;
			g_passMs = 0;
			++g_passId;
			g_stack.clear();
			g_stack.emplace_back(root);
		}
		ZoneScopedN("TextureStream Durchlauf");
		UpdateCamera();
		++g_passFrames;
		const auto t0 = Clock::now();
		g_sightNow = t0;
		const auto budget = std::chrono::duration<double, std::milli>(std::clamp(cfg.budgetMs, 0.05f, 5.0f));
		std::uint32_t n = 0;
		while (!g_stack.empty()) {
			const auto obj = std::move(g_stack.back());
			g_stack.pop_back();
			if (obj) {
				Visit(obj.get(), g_stack, 0.0f);
			}
			++n;
			if ((n & 31) == 0 && Clock::now() - t0 >= budget) {
				break;
			}
		}
		g_passNodes += n;
		g_passMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
		if (g_stack.empty()) {
			g_passActive = false;
			g_passEnd = Clock::now();
			g_lastPassDuration = std::min<Clock::duration>(g_passEnd - g_passStart, 5s);
			++g_stats.passes;
			g_stats.passFrames += g_passFrames;
			g_stats.passNodes += g_passNodes;
			g_stats.passMs += g_passMs;
			g_act.passEnd = true;
			const auto pe0 = Clock::now();
			PassEnd();
			// Abschluss laeuft am Stueck ueber alle Texturen - gemessen, bevor er auf mehrere Bilder verteilt wird
			const double peMs = std::chrono::duration<double, std::milli>(Clock::now() - pe0).count();
			g_stats.passEndMs += peMs;
			g_stats.passEndMaxMs = std::max(g_stats.passEndMaxMs, peMs);
		}
	}
}
