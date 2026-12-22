#include "LightShadowCache.h"
#include "Occlusion.h"

#include "Config.h"
#include "Features.h"
#include "SceneUtil.h"
#include "ShadowCulling.h"
#include "Stats.h"

#include <unordered_set>

namespace LightShadowCache
{
	namespace
	{
		enum class Mode : int
		{
			kNormal,  // wie die Engine: alles zeichnen
			kWait,    // wie normal; danach die vollstaendige Karte sichern (fuer den Aufbau-Frame, s. kBuild)
			kBuild,   // nur Unbewegliche zeichnen, in den Cache kopieren, dann die vollstaendige Karte des Vorframes zurueck
			kCached   // Cache zurueckkopieren, nur Bewegliche (und neu Hinzugekommene) zeichnen
		};

		constexpr std::uint32_t kMaxLights = 16;      // gleichzeitig verwaltete Schattenlichter
		constexpr std::uint32_t kMaxCams = 4;         // Schattenkarten je Licht (Fackel: 2 Halbkugeln)
		constexpr std::uint32_t kStableFrames = 3;    // so lange muss ein Licht ruhen, bevor aufgebaut wird
		constexpr std::uint32_t kMaxExtras = 256;     // so viele neu hinzugekommene werden zusaetzlich gezeichnet
		constexpr float         kMoveEpsilon = 0.5f;  // Einheiten - darueber gilt das Licht als bewegt (Flackern)

		// Eine Fackel zeichnet beide Halbkugeln in DIESELBE Ebene der Schattenkarten-Sammlung (zwei Bildhaelften).
		// Tiefen-Texturen lassen sich nur ganz kopieren -> Cache je Licht: vor der ersten Karte zurueckkopieren,
		// nach der letzten sichern. Lichter, deren Karten in verschiedenen Ebenen liegen, werden nicht gecacht.
		struct LightState
		{
			std::atomic<const RE::BSShadowLight*>                  light{ nullptr };
			std::array<std::atomic<const RE::NiCamera*>, kMaxCams> cams{};
			std::atomic<int>                                       mode{ static_cast<int>(Mode::kNormal) };
			// Main-Thread
			std::array<RE::NiTransform, kMaxCams> pose{};
			std::uint32_t                         camCount = 0;
			float                                 radius = 0;
			// Lage der Schattenkameras und Radius beim Aufbau (Render-Thread): der Cache passt nur zu genau dieser Projektion.
			// Bis 1.0.55 nur gegen den Vorframe verglichen - ein flackerndes Licht, das pro Frame < 0,5 Einheiten wandert,
			// galt nie als bewegt, die Karte lief langsam aus der Projektion (Pulsieren an Feuern, Lux)
			std::array<RE::NiTransform, kMaxCams> buildPose{};
			float                                 buildRadius = 0;
			std::uint32_t                         stableFrames = 0;
			std::uint32_t                         lastSeen = 0;
			std::uint32_t                         failCount = 0;  // fehlgeschlagene Aufbauten in Folge
			std::uint32_t                         retryAt = 0;    // erst ab diesem Frame wieder aufbauen
			bool                                  valid = false;        // Cache-Inhalt passt
			bool                                  built = false;        // Aufbau-Frame: Kopie gesichert
			bool                                  drawn = false;        // in diesem Frame gezeichnet
			std::uint32_t                         drawnMask = 0;   // erfolgreich verarbeitete Karten in diesem Frame
			bool                                  unsupported = false;  // Karten in verschiedenen Ebenen
			bool                                  uncovered = false;    // Aufbau: Draws ausserhalb des Filters (Figur koennte im Cache stecken)
			REX::W32::ID3D11Texture2D*            tex = nullptr;        // eigene Kopie der Ebene
			bool                                  prebuilt = false;     // g_prevTex im letzten Frame gesichert
			REX::W32::ID3D11Texture2D*            boundTex = nullptr;   // Ebene der 1. Karte in diesem Frame (Vergleich)
			std::uint32_t                         boundSub = 0;
			std::uint32_t                         texW = 0, texH = 0, texFormat = 0;
			// Inhalt des Caches - nur im Main-Thread (Zeichnen, OnFrame); Filter prueft das statt einer Sperre je Draw
			struct Entry
			{
				RE::NiTransform pose;  // Lage beim Aufbau
				std::uint32_t   seen;  // Frame der letzten Pruefung (doppelte Aufnahme nur einmal zaehlen)
				RE::BSFixedString name;  // besitzt den String; erkannt auch eine wiederverwendete Geometry-Adresse
				const void*     rendererData = nullptr;
				const void*     vertexBuffer = nullptr;
				const void*     indexBuffer = nullptr;
			};
			std::mutex                                       lock;
			std::unordered_map<const RE::BSGeometry*, Entry> statics;   // Inhalt des Caches
			std::unordered_set<const RE::BSGeometry*>        extras;    // seit dem Aufbau hinzugekommen: zusaetzlich zeichnen
			std::unordered_set<const RE::BSGeometry*>        promoted;  // gelernte Bewegliche
			std::uint32_t                                    matched = 0;
			bool                                             broken = false;   // bewegt/weggefallen -> neu aufbauen
		};
		std::array<LightState, kMaxLights> g_lights;
		// Vollstaendige Karte des Vorframes (Aufbau ohne Blinken) - nur waehrend Wait/Build eines Lichts gebraucht, deshalb
		// EINE Kopie fuer alle: immer nur ein Licht baut gleichzeitig auf (g_prevOwner). Bis 1.0.61 je Licht eine eigene
		// (bei 16 Lichtern und 4096er-Schattenkarten bis ~1 GB VRAM zusaetzlich).
		REX::W32::ID3D11Texture2D* g_prevTex = nullptr;
		std::uint32_t              g_prevW = 0, g_prevH = 0, g_prevFormat = 0;
		const void*                g_prevOwner = nullptr;  // Licht (LightState), das gerade wartet/aufbaut
		std::atomic<std::uint32_t>         g_frame{ 0 };
		std::atomic<std::uint32_t>         g_mainThreadId{ 0 };  // gesetzt in OnFrame
		// Spiel pausiert (F1-Menue, Menues): gezeichnet wird weiter, der Frame-Beginn (Spieler-Update) laeuft aber nicht.
		// Ohne ihn stimmen die Modi nicht mehr (1.0.28: Lichter gingen im F1-Menue nacheinander aus) -> in solchen
		// Bildern alles normal zeichnen. Entschieden je Bild an der Bildausgabe: lief seit der letzten kein Frame-Beginn?
		std::atomic<bool> g_onFrameSeen{ false };
		std::atomic<bool> g_stalled{ false };
		// Bildausgaben seit dem letzten Frame-Beginn. Erst ab der zweiten ohne Frame-Beginn gilt das Spiel als pausiert:
		// mit Frame Generation / Overlays kann es mehr als eine Ausgabe je Spiel-Frame geben - bis 1.0.56 galt dann jeder
		// Frame als Pause, der Cache baute staendig neu auf
		std::uint32_t     g_presentsSinceFrame = 0;
		// Welche Lichter in diesem Frame in welche Ebene zeichnen: teilen sich zwei eine Ebene, wuerde das Zurueckkopieren
		// des einen die Karte des anderen ueberschreiben -> beide nicht cachen
		struct SliceUse
		{
			REX::W32::ID3D11Texture2D* tex = nullptr;
			std::uint32_t              sub = 0;
			const void*                owner = nullptr;
		};
		std::array<SliceUse, 32> g_sliceUse{};
		std::uint32_t            g_sliceUseCount = 0;
		std::uint32_t            g_sliceShared = 0;  // Bericht
		bool                               g_installed = false;
		bool                               g_drawFilter = false;
		// Gerade gezeichnete Schattenkarte (Render-Thread, nur waehrend des Zeichen-Aufrufs gesetzt)
		LightState*   g_curLight = nullptr;
		Mode          g_curMode = Mode::kNormal;
		std::uint32_t g_curSetups = 0, g_curPasses = 0;  // Utility-Draws / davon durch den Filter gelaufen

		struct Window
		{
			std::uint64_t frames = 0, cachedMaps = 0, builds = 0, normalMaps = 0;
			std::uint64_t lightMoved = 0, removed = 0, promoted = 0, extraFull = 0, buildFailed = 0, unsupported = 0, uncoveredDraws = 0;
		} g_win;
		std::atomic<std::uint64_t> g_saved{ 0 }, g_drawnDynamic{ 0 }, g_drawnExtra{ 0 };
		std::uint32_t              g_frameBuilds = 0;  // Main-Thread

		std::uint64_t Mix64(std::uint64_t a_x) noexcept
		{
			a_x += 0x9E3779B97F4A7C15ull;
			a_x = (a_x ^ (a_x >> 30)) * 0xBF58476D1CE4E5B9ull;
			a_x = (a_x ^ (a_x >> 27)) * 0x94D049BB133111EBull;
			return a_x ^ (a_x >> 31);
		}

		std::uint64_t Quant(float a_v, float a_scale) noexcept
		{
			return static_cast<std::uint64_t>(static_cast<std::int64_t>(a_v * a_scale));
		}

		// Bewegt im Sinne des Schattens? Winziges Zittern (Physik in Ruhe, Rechenungenauigkeit) zaehlt nicht - die
		// gerundete Pruefsumme von 1.0.22-1.0.27 sprang dabei ueber Rundungsgrenzen und loeste staendig Neuaufbau aus
		bool MeshMoved(const RE::NiTransform& a_a, const RE::NiTransform& a_b) noexcept
		{
			const float dx = a_a.translate.x - a_b.translate.x, dy = a_a.translate.y - a_b.translate.y, dz = a_a.translate.z - a_b.translate.z;
			if (dx * dx + dy * dy + dz * dz > 2.0f * 2.0f || std::abs(a_a.scale - a_b.scale) > 0.01f) {
				return true;
			}
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					if (std::abs(a_a.rotate.entry[r][c] - a_b.rotate.entry[r][c]) > 0.01f) {
						return true;
					}
				}
			}
			return false;
		}

		LightState::Entry GeometryEntry(const RE::BSGeometry& a_geom)
		{
			const auto& data = a_geom.GetGeometryRuntimeData();
			const auto* rd = data.rendererData;
			return { a_geom.world, 0, a_geom.name, rd, rd ? rd->vertexBuffer : nullptr, rd ? rd->indexBuffer : nullptr };
		}

		bool SameGeometryIdentity(const LightState::Entry& a_entry, const RE::BSGeometry& a_geom) noexcept
		{
			const auto& data = a_geom.GetGeometryRuntimeData();
			const auto* rd = data.rendererData;
			return a_entry.name == a_geom.name && a_entry.rendererData == rd &&
			       a_entry.vertexBuffer == (rd ? rd->vertexBuffer : nullptr) && a_entry.indexBuffer == (rd ? rd->indexBuffer : nullptr);
		}

		std::mutex                                     g_moverLock;
		std::unordered_map<std::string, std::uint32_t> g_movers;  // Namen der Meshes, die einen Neuaufbau ausloesten

		void RecordMover(const RE::BSGeometry& a_geom) noexcept
		{
			if (!Config::analysis.load(std::memory_order_relaxed)) {
				return;  // Namen und Lock nur fuer den Analyse-Bericht
			}
			try {
				std::scoped_lock lock(g_moverLock);
				if (g_movers.size() < 256) {
					++g_movers[a_geom.name.c_str() ? a_geom.name.c_str() : ""];
				}
			} catch (...) {
			}
		}

		std::uint64_t PoseHash(const RE::NiTransform& a_w) noexcept
		{
			std::uint64_t h = Mix64(Quant(a_w.translate.x, 4.0f));
			h = Mix64(h ^ Quant(a_w.translate.y, 4.0f));
			h = Mix64(h ^ Quant(a_w.translate.z, 4.0f));
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					h = Mix64(h ^ Quant(a_w.rotate.entry[r][c], 1000.0f));
				}
			}
			return Mix64(h ^ Quant(a_w.scale, 1000.0f));
		}

		// Figuren und alles, was an ihnen haengt (Waffen, Schilde, Pfeile, getragene Gegenstaende), sowie Effekte
		bool IsDynamic(RE::BSGeometry& a_geom) noexcept
		{
			if (a_geom.GetGeometryRuntimeData().skinInstance) {
				return true;
			}
			const auto prop = a_geom.GetGeometryRuntimeData().shaderProperty.get();
			if (prop && netimmerse_cast<RE::BSEffectShaderProperty*>(prop)) {
				return true;
			}
			// Wind (Baeume) und Vertex-Animation bewegen das Mesh, ohne seine Lage zu aendern -> Schatten fror im Cache ein
			if (prop && prop->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim)) {
				return true;
			}
			if (netimmerse_cast<RE::BSDynamicTriShape*>(&a_geom)) {
				return true;
			}
			RE::NiAVObject* obj = &a_geom;
			for (int depth = 0; obj && depth < 32; ++depth, obj = obj->parent) {
				if (const auto ref = SceneUtil::OwnUserData(obj)) {
					return ref->IsActor();
				}
			}
			return false;
		}

		LightState* FindByCamera(const RE::NiCamera* a_camera, std::uint32_t* a_index = nullptr) noexcept
		{
			for (auto& l : g_lights) {
				if (!l.light.load(std::memory_order_relaxed)) {
					continue;
				}
				for (std::uint32_t i = 0; i < kMaxCams; ++i) {
					if (l.cams[i].load(std::memory_order_relaxed) == a_camera) {
						if (a_index) {
							*a_index = i;
						}
						return &l;
					}
				}
			}
			return nullptr;
		}

		LightState* FindByLight(const RE::BSShadowLight* a_light) noexcept
		{
			for (auto& l : g_lights) {
				if (l.light.load(std::memory_order_relaxed) == a_light) {
					return &l;
				}
			}
			return nullptr;
		}

		int DebugMode() noexcept
		{
			return static_cast<int>(Config::lightShadowCache.debugMode + 0.5f);
		}

		bool PoseChanged(const RE::NiTransform& a_a, const RE::NiTransform& a_b) noexcept
		{
			const float dx = a_a.translate.x - a_b.translate.x, dy = a_a.translate.y - a_b.translate.y, dz = a_a.translate.z - a_b.translate.z;
			if (dx * dx + dy * dy + dz * dz > kMoveEpsilon * kMoveEpsilon) {
				return true;
			}
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) {
					if (std::abs(a_a.rotate.entry[r][c] - a_b.rotate.entry[r][c]) > 1e-4f) {
						return true;
					}
				}
			}
			return false;
		}

		void ClearSets(LightState& a_l) noexcept
		{
			std::scoped_lock lock(a_l.lock);
			a_l.statics.clear();
			a_l.extras.clear();
			a_l.matched = 0;
			a_l.broken = false;
		}

		void InvalidateCache(LightState& a_l) noexcept
		{
			a_l.valid = a_l.built = a_l.prebuilt = false;
			a_l.drawnMask = 0;
		}

		void Drop(LightState& a_l) noexcept
		{
			if (a_l.tex) {
				a_l.tex->Release();
				a_l.tex = nullptr;
			}
			if (g_prevOwner == &a_l) {
				g_prevOwner = nullptr;
			}
			a_l.prebuilt = false;
			ClearSets(a_l);
			{
				std::scoped_lock lock(a_l.lock);
				a_l.promoted.clear();
			}
			a_l.valid = a_l.built = a_l.drawn = a_l.unsupported = a_l.uncovered = false;
			a_l.drawnMask = 0;
			a_l.stableFrames = a_l.camCount = 0;
			a_l.mode.store(static_cast<int>(Mode::kNormal), std::memory_order_relaxed);
			for (auto& c : a_l.cams) {
				c.store(nullptr, std::memory_order_relaxed);
			}
			a_l.light.store(nullptr, std::memory_order_relaxed);
		}

		// Ziel-Textur und Unterressource einer Schattenkarte
		REX::W32::ID3D11Texture2D* TargetTexture(const RE::BSShadowLight::ShadowmapDescriptor& a_d, std::uint32_t& a_sub) noexcept
		{
			const auto renderer = RE::BSGraphics::Renderer::GetSingleton();
			const auto target = static_cast<std::uint32_t>(a_d.renderTarget);
			if (!renderer || target >= RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL) {
				return nullptr;
			}
			const auto tex = renderer->GetDepthStencilData().depthStencils[target].texture;
			if (!tex) {
				return nullptr;
			}
			REX::W32::D3D11_TEXTURE2D_DESC desc{};
			tex->GetDesc(&desc);
			if (a_d.shadowmapIndex >= desc.arraySize || desc.sampleDesc.count != 1) {
				return nullptr;
			}
			a_sub = a_d.shadowmapIndex * desc.mipLevels;
			return tex;
		}

		bool EnsureTexture(REX::W32::ID3D11Texture2D*& a_tex, std::uint32_t& a_w, std::uint32_t& a_h, std::uint32_t& a_format, REX::W32::ID3D11Texture2D* a_src,
			bool& a_recreated) noexcept
		{
			REX::W32::D3D11_TEXTURE2D_DESC desc{};
			a_src->GetDesc(&desc);
			if (a_tex && a_w == desc.width && a_h == desc.height && a_format == static_cast<std::uint32_t>(desc.format)) {
				return true;
			}
			a_recreated = true;  // neue Kopie ist leer - Inhalt erst nach dem naechsten Aufbau gueltig
			if (a_tex) {
				a_tex->Release();
				a_tex = nullptr;
			}
			desc.arraySize = 1;
			desc.mipLevels = 1;
			desc.usage = REX::W32::D3D11_USAGE_DEFAULT;
			desc.bindFlags = 0;
			desc.cpuAccessFlags = 0;
			desc.miscFlags = 0;
			const auto device = RE::BSGraphics::Renderer::GetDevice();
			if (!device || device->CreateTexture2D(&desc, nullptr, &a_tex) < 0 || !a_tex) {
				a_tex = nullptr;
				return false;
			}
			a_w = desc.width;
			a_h = desc.height;
			a_format = static_cast<std::uint32_t>(desc.format);
			return true;
		}

		bool EnsureCacheTexture(LightState& a_l, REX::W32::ID3D11Texture2D* a_src, bool& a_recreated) noexcept
		{
			a_recreated = false;
			return EnsureTexture(a_l.tex, a_l.texW, a_l.texH, a_l.texFormat, a_src, a_recreated) &&
			       EnsureTexture(g_prevTex, g_prevW, g_prevH, g_prevFormat, a_src, a_recreated);
		}

		// Kopieren bei abgehaengten Render-Zielen (die Schattenkarte ist gerade als Tiefenpuffer gebunden).
		// Nur auf dem Frame-Thread und mit vorhandenem Context; false bedeutet: Cache nicht als gesichert behandeln.
		bool CopyUnbound(REX::W32::ID3D11Resource* a_dst, std::uint32_t a_dstSub, REX::W32::ID3D11Resource* a_src, std::uint32_t a_srcSub) noexcept
		{
			if (!a_dst || !a_src || ::GetCurrentThreadId() != g_mainThreadId.load(std::memory_order_relaxed)) {
				return false;
			}
			const auto renderer = RE::BSGraphics::Renderer::GetSingleton();
			const auto context = renderer ? renderer->GetRuntimeData().context : nullptr;
			if (!context) {
				return false;
			}
			REX::W32::ID3D11RenderTargetView* rtvs[8]{};
			REX::W32::ID3D11DepthStencilView* dsv = nullptr;
			context->OMGetRenderTargets(8, rtvs, &dsv);
			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->CopySubresourceRegion(a_dst, a_dstSub, 0, 0, 0, a_src, a_srcSub, nullptr);
			context->OMSetRenderTargets(8, rtvs, dsv);
			for (auto& v : rtvs) {
				if (v) {
					v->Release();
				}
			}
			if (dsv) {
				dsv->Release();
			}
			return true;
		}

		// Das aktive Schattenlicht zur Kamera samt Kartenindex (Main-Thread)
		const RE::BSShadowLight* FindActiveLight(const RE::NiCamera* a_camera, std::uint32_t& a_index) noexcept
		{
			const auto ssn = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			if (!ssn) {
				return nullptr;
			}
			for (const auto& light : ssn->GetRuntimeData().activeShadowLights) {
				if (!light) {
					continue;
				}
				const auto& descs = light->GetRuntimeData().shadowmapDescriptors;
				for (std::uint32_t i = 0; i < descs.size(); ++i) {
					if (descs[i].camera.get() == a_camera) {
						a_index = i;
						return light.get();
					}
				}
			}
			return nullptr;
		}

		// ID 107604 (+0x167) ruft hier das Zeichnen einer Schattenkarte auf (Kamera, Shader-Akkumulator, Flags)
		// Gebundener Tiefenpuffer: Textur (nicht besessen, lebt in der Engine) und Unterressource der gebundenen Ebene
		REX::W32::ID3D11Texture2D* BoundDepth(std::uint32_t& a_sub) noexcept
		{
			const auto renderer = RE::BSGraphics::Renderer::GetSingleton();
			const auto context = renderer ? renderer->GetRuntimeData().context : nullptr;
			if (!context) {
				return nullptr;
			}
			REX::W32::ID3D11RenderTargetView* rtvs[1]{};
			REX::W32::ID3D11DepthStencilView* dsv = nullptr;
			context->OMGetRenderTargets(1, rtvs, &dsv);
			if (rtvs[0]) {
				rtvs[0]->Release();
			}
			if (!dsv) {
				return nullptr;
			}
			REX::W32::D3D11_DEPTH_STENCIL_VIEW_DESC d{};
			dsv->GetDesc(&d);
			REX::W32::ID3D11Resource* res = nullptr;
			dsv->GetResource(&res);
			dsv->Release();
			if (!res) {
				return nullptr;
			}
			const auto tex = static_cast<REX::W32::ID3D11Texture2D*>(res);  // DSV einer 2D-Textur(-Sammlung)
			res->Release();  // die Engine haelt die Textur
			REX::W32::D3D11_TEXTURE2D_DESC td{};
			tex->GetDesc(&td);
			const auto dim = static_cast<int>(d.viewDimension);
			if (td.sampleDesc.count != 1) {
				return nullptr;
			}
			if (dim == 4) {  // TEXTURE2DARRAY
				if (d.texture2DArray.arraySize != 1 || d.texture2DArray.firstArraySlice >= td.arraySize) {
					return nullptr;
				}
				a_sub = d.texture2DArray.firstArraySlice * td.mipLevels + d.texture2DArray.mipSlice;
			} else if (dim == 3) {  // TEXTURE2D
				a_sub = d.texture2D.mipSlice;
			} else {
				return nullptr;
			}
			return tex;
		}

		// Diagnose (Analyse-Protokoll): wohin zeichnet jede Schattenkarte wirklich? Ebene/Ausschnitt laut Deskriptor
		// gegen den tatsaechlich gebundenen Tiefenpuffer und Viewport (vor und nach dem Zeichnen)
		std::uint32_t g_targetDiagLeft = 0;
		std::uint32_t g_targetDiagFrame = 0;

		struct BoundTarget
		{
			std::int64_t  slice = -1, arraySize = -1;
			float         vx = -1, vy = -1, vw = -1, vh = -1;
		};

		BoundTarget ReadBound() noexcept
		{
			BoundTarget b;
			const auto renderer = RE::BSGraphics::Renderer::GetSingleton();
			const auto context = renderer ? renderer->GetRuntimeData().context : nullptr;
			if (!context) {
				return b;
			}
			REX::W32::ID3D11RenderTargetView* rtvs[1]{};
			REX::W32::ID3D11DepthStencilView* dsv = nullptr;
			context->OMGetRenderTargets(1, rtvs, &dsv);
			if (rtvs[0]) {
				rtvs[0]->Release();
			}
			if (dsv) {
				REX::W32::D3D11_DEPTH_STENCIL_VIEW_DESC d{};
				dsv->GetDesc(&d);
				if (static_cast<int>(d.viewDimension) == 4) {  // TEXTURE2DARRAY
					b.slice = d.texture2DArray.firstArraySlice;
					b.arraySize = d.texture2DArray.arraySize;
				} else {
					b.slice = 1000 + static_cast<int>(d.viewDimension);
				}
				dsv->Release();
			}
			std::uint32_t            n = 1;
			REX::W32::D3D11_VIEWPORT vp{};
			context->RSGetViewports(&n, &vp);
			if (n) {
				b.vx = vp.topLeftX;
				b.vy = vp.topLeftY;
				b.vw = vp.width;
				b.vh = vp.height;
			}
			return b;
		}

		struct DrawShadowmap
		{
			static void DiagDraw(RE::NiCamera* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				std::uint32_t idx = 0;
				const auto    light = FindActiveLight(a_camera, idx);
				const auto    before = ReadBound();
				func(a_camera, a_accumulator, a_flags);
				const auto after = ReadBound();
				if (!light) {
					logger::info("[LightCache-Target] sun/other camera {} | bound slice {} (of {}) vp {:.0f},{:.0f} {:.0f}x{:.0f} -> after slice {} vp {:.0f},{:.0f} {:.0f}x{:.0f}",
						static_cast<const void*>(a_camera), before.slice, before.arraySize, before.vx, before.vy, before.vw, before.vh, after.slice, after.vx, after.vy, after.vw, after.vh);
					return;
				}
				const auto& d = light->GetRuntimeData().shadowmapDescriptors[idx];
				const auto  port = reinterpret_cast<const std::int32_t*>(&d.port);  // NiRect-Felder sind protected
				logger::info("[LightCache-Target] light {} ({}) map {}/{} | desc target {} slice {} port L{} R{} T{} B{} clear {} | bound slice {} (of {}) vp {:.0f},{:.0f} {:.0f}x{:.0f} -> after slice {} vp {:.0f},{:.0f} {:.0f}x{:.0f}",
					static_cast<const void*>(light), const_cast<RE::BSShadowLight*>(light)->GetIsParabolicLight() ? "omni" : (const_cast<RE::BSShadowLight*>(light)->GetIsFrustumLight() ? "spot" : "other"), idx,
					light->GetRuntimeData().shadowmapDescriptors.size(), static_cast<std::uint32_t>(d.renderTarget), d.shadowmapIndex, port[0], port[1], port[2],
					port[3], d.clearRenderTarget, before.slice, before.arraySize, before.vx, before.vy, before.vw, before.vh, after.slice, after.vx, after.vy, after.vw, after.vh);
			}

			// Ebene merken; teilt sie sich ein anderes Licht in diesem Frame, beide nicht mehr cachen
			static void NoteSlice(LightState* a_l) noexcept
			{
				std::uint32_t sub = 0;
				const auto    tex = BoundDepth(sub);
				if (!tex) {
					return;
				}
				for (std::uint32_t i = 0; i < g_sliceUseCount; ++i) {
					auto& u = g_sliceUse[i];
					if (u.tex == tex && u.sub == sub) {
						if (u.owner != a_l) {
							a_l->unsupported = true;
							if (const auto other = const_cast<LightState*>(static_cast<const LightState*>(u.owner))) {
								other->unsupported = true;
							}
							++g_sliceShared;
						}
						return;
					}
				}
				if (g_sliceUseCount < g_sliceUse.size()) {
					g_sliceUse[g_sliceUseCount++] = { tex, sub, a_l };
				}
			}

			static void thunk(RE::NiCamera* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				ZoneScopedN("Schattenkarte zeichnen");  // Licht-Cache, Fernschatten-Cache, Fackelschatten, Figurenteile
				// Filter beim Draw (ShadowCulling): kleine Figurenteile, Fackelschatten - dafuer die Kamera der Karte und ob
				// dieser Cache sie verwaltet (dann entscheidet er ueber Unbewegliches)
				const LightState* l = a_camera ? FindByCamera(a_camera) : nullptr;
				const auto        mode = l ? static_cast<Mode>(l->mode.load(std::memory_order_relaxed)) : Mode::kNormal;
				ShadowCulling::SetShadowMapContext(a_camera, mode == Mode::kBuild || mode == Mode::kCached || mode == Mode::kWait);
				ShadowCulling::SetInShadowMapDraw(true);
				Draw(a_camera, a_accumulator, a_flags);
				ShadowCulling::SetInShadowMapDraw(false);
				ShadowCulling::SetShadowMapContext(nullptr, false);
			}

			static void Draw(RE::NiCamera* a_camera, void* a_accumulator, std::uint32_t a_flags)
			{
				// Diagnose: alle 5 s die Schattenkarten von 3 Frames protokollieren
				if (g_targetDiagLeft > 0 && Config::analysis.load(std::memory_order_relaxed)) {
					DiagDraw(a_camera, a_accumulator, a_flags);
					return;
				}
				LightState* l = a_camera ? FindByCamera(a_camera) : nullptr;
				// Ferne Sonnenkaskade (eigener Cache in ShadowCulling, gleiches Verfahren)
				if (!l && g_drawFilter && ShadowCulling::FarBeginDraw(a_camera)) {
					func(a_camera, a_accumulator, a_flags);
					ShadowCulling::FarEndDraw();
					return;
				}
				if (l && ::GetCurrentThreadId() != g_mainThreadId.load(std::memory_order_relaxed)) {
					// Nie Kopien oder Cache-Zustaende auf einem fremden Render-Thread anfassen.
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					return;
				}
				if (l) {
					NoteSlice(l);  // auch normal gezeichnete verwaltete Lichter: ihre Karte koennte ueberschrieben werden
				}
				const auto  mode = l ? static_cast<Mode>(l->mode.load(std::memory_order_relaxed)) : Mode::kNormal;
				if (mode != Mode::kBuild && mode != Mode::kCached && mode != Mode::kWait) {
					func(a_camera, a_accumulator, a_flags);
					return;
				}
				if (g_stalled.load(std::memory_order_relaxed)) {
					func(a_camera, a_accumulator, a_flags);  // Pause: alles wurde normal aufgenommen
					InvalidateCache(*l);                        // nach dem Fortsetzen neu aufbauen
					return;
				}
				std::uint32_t idx = 0;
				const auto    light = FindActiveLight(a_camera, idx);
				if (!light || light != l->light.load(std::memory_order_relaxed)) {
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					++g_win.buildFailed;
					return;
				}
				if (l->unsupported) {
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					return;
				}
				const auto& descs = light->GetRuntimeData().shadowmapDescriptors;
				if (idx >= descs.size() || descs[idx].camera.get() != a_camera) {
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					++g_win.buildFailed;
					return;
				}
				// Ziel = der gerade gebundene Tiefenpuffer (nicht der Deskriptor: bei Fackeln steht in der 2. Halbkugel eine
				// veraltete Ebene, gezeichnet wird in die untere Haelfte der Ebene der 1. Halbkugel - Messung 1.0.26)
				std::uint32_t sub = 0;
				const auto    target = BoundDepth(sub);
				if (idx == 0) {
					l->boundTex = target;
					l->boundSub = sub;
				} else if (target != l->boundTex || sub != l->boundSub) {
					l->unsupported = true;  // Karten eines Lichts in verschiedenen Ebenen
				}
				std::uint32_t expectedSub = 0;
				const auto    expected = TargetTexture(descs[idx], expectedSub);
				const bool    descriptorMatch = expected && target == expected && sub == expectedSub;
				// Bei parabolischen Lichtern ist der Deskriptor der zweiten Halbkugel bekanntlich veraltet;
				// sie zeichnet in dieselbe Ebene wie Karte 0. Alle anderen Karten muessen exakt passen.
				const bool sharedParabolic = idx > 0 && target == l->boundTex && sub == l->boundSub &&
					const_cast<RE::BSShadowLight*>(light)->GetIsParabolicLight();
				if (!target || (!descriptorMatch && !sharedParabolic)) {
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					++g_win.buildFailed;
					return;
				}
				bool recreated = false;
				if (!target || l->unsupported || !EnsureCacheTexture(*l, target, recreated)) {
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					++g_win.buildFailed;
					return;
				}
				const auto  niLight = light->light.get();
				const float radius = niLight ? niLight->GetLightRuntimeData().radius.x : 0.0f;
				if (mode == Mode::kCached && (recreated || idx >= kMaxCams || PoseChanged(a_camera->world, l->buildPose[idx]) ||
												 std::abs(radius - l->buildRadius) > kMoveEpsilon)) {
					// Cache passt nicht zur aktuellen Projektion (Licht gewandert, Radius geaendert, Kopie neu angelegt):
					// normal zeichnen und neu aufbauen
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					++g_win.lightMoved;
					return;
				}
				if (mode == Mode::kBuild && idx < kMaxCams) {
					l->buildPose[idx] = a_camera->world;
					l->buildRadius = radius;
				}
				if (mode == Mode::kWait) {
					func(a_camera, a_accumulator, a_flags);  // normal, alles
					if (idx < kMaxCams) {
						l->drawnMask |= 1u << idx;
					}
					if (idx + 1 == descs.size()) {
						const auto mapCount = static_cast<std::uint32_t>(descs.size());
						const bool complete = mapCount > 0 && mapCount <= kMaxCams && l->drawnMask == ((1u << mapCount) - 1);
						// Vollstaendige Karte nur nach allen Karten und erfolgreicher Kopie fuer den Aufbau-Frame sichern.
						l->prebuilt = complete && CopyUnbound(g_prevTex, 0, target, sub);
						if (!l->prebuilt) {
							InvalidateCache(*l);
							++g_win.buildFailed;
						}
					}
					return;
				}
				if (mode == Mode::kCached && idx == 0 && !CopyUnbound(target, sub, l->tex, 0)) {
					// Keine Rückkopie -> nicht mit gefiltertem Draw beginnen.
					func(a_camera, a_accumulator, a_flags);
					InvalidateCache(*l);
					++g_win.buildFailed;
					return;
				}
				l->drawn = true;
				g_curLight = l;
				g_curMode = mode;
				g_curSetups = g_curPasses = 0;
				func(a_camera, a_accumulator, a_flags);  // Cache-Frame: nur Bewegliche, Aufbau: nur Unbewegliche (SkipDraw)
				g_curLight = nullptr;
				if (g_curSetups > g_curPasses) {
					g_win.uncoveredDraws += g_curSetups - g_curPasses;
					if (mode == Mode::kBuild) {
						l->uncovered = true;  // eine Figur koennte im Cache gelandet sein
					}
				}
				if (mode == Mode::kBuild && idx + 1 == descs.size()) {
					if (idx >= kMaxCams) {
						InvalidateCache(*l);
						++g_win.buildFailed;
					} else {
						const auto mapCount = static_cast<std::uint32_t>(descs.size());
						const auto completedMask = l->drawnMask | (1u << idx);
						const bool complete = mapCount > 0 && mapCount <= kMaxCams && completedMask == ((1u << mapCount) - 1);
						const bool saved = CopyUnbound(l->tex, 0, target, sub);       // nach der letzten Karte: nur Unbewegliche sichern
						const bool restored = DebugMode() == 2 || CopyUnbound(target, sub, g_prevTex, 0);  // Vorframe sichtbar halten
						l->built = complete && saved && restored;
						if (!l->built) {
							InvalidateCache(*l);
							++g_win.buildFailed;
						}
					}
				}
				if (idx < kMaxCams) {
					l->drawnMask |= 1u << idx;
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		if (!REL::Module::IsAE()) {
			Features::Report("Shadow cache for static lights", "Schatten fester Lichter zwischenspeichern", false, "Anniversary Edition only", true);
			return;
		}
		const REL::Relocation<std::uintptr_t> site{ REL::ID(107604), 0x167 };
		const REL::Relocation<std::uintptr_t> target{ REL::ID(106436) };
		if (!Features::IsCall(site.address(), target.address())) {
			Features::Report("Shadow cache for static lights", "Schatten fester Lichter zwischenspeichern", false, "draw call site ID 107604+0x167 differs");
			return;
		}
		DrawShadowmap::func = SKSE::GetTrampoline().write_call<5>(site.address(), DrawShadowmap::thunk);
		g_installed = true;
		Features::Report("Shadow cache for static lights", "Schatten fester Lichter zwischenspeichern", true);
		logger::info("Hook installed: shadow map draw (ID 107604+0x167) - shadow cache for static lights");
	}

	bool DrawFilterInstalled() noexcept { return g_drawFilter; }

	bool DrawFilterReady() noexcept
	{
		return g_installed && g_drawFilter;
	}

	void SetDrawFilterInstalled() noexcept
	{
		g_drawFilter = true;
	}

	void OnUtilityDraw() noexcept
	{
		if (g_curLight) {
			++g_curSetups;
		}
	}

	namespace
	{
		bool Filter(LightState* l, RE::BSGeometry& geom) noexcept;
	}

	bool SkipDraw(const RE::BSRenderPass& a_pass) noexcept
	{
		LightState* const l = g_curLight;
		if (!l) {
			return false;
		}
		const bool skip = a_pass.geometry && Filter(l, *a_pass.geometry);
		if (!skip) {
			++g_curPasses;  // wird gezeichnet -> SetupGeometry folgt
		}
		return skip;
	}

	namespace
	{
	bool Filter(LightState* l, RE::BSGeometry& geom) noexcept
	{
		// Alles hier laeuft im Main-Thread (Skyrim zeichnet dort) - bis 1.0.62 trotzdem mit Sperre je Draw. Sollte doch einmal
		// ein anderer Thread zeichnen: normal zeichnen und den Cache nicht anfassen.
		if (::GetCurrentThreadId() != g_mainThreadId.load(std::memory_order_relaxed)) {
			return false;
		}
		const auto mode = g_curMode;
		try {
			if (mode == Mode::kBuild) {
				const bool dynamic = IsDynamic(geom);
				if (dynamic || l->promoted.contains(&geom)) {
					return true;  // Aufbau-Frame: nur Unbewegliche in die Karte
				}
				l->statics.try_emplace(&geom, GeometryEntry(geom));
				return false;
			}
			// Cache-Frame
			if (DebugMode() == 3) {
				return false;  // Pruef-Modus: zurueckkopieren, aber alles zeichnen
			}
			const bool diag = Config::analysis.load(std::memory_order_relaxed);
			if (l->promoted.contains(&geom)) {
				if (diag) {
					g_drawnDynamic.fetch_add(1, std::memory_order_relaxed);
				}
				return false;
			}
			// Beim Aufbau als unbeweglich eingestuft -> IsDynamic (Elternkette bis 32 Ebenen) nicht erneut; bis 1.0.57 lief
			// es fuer jeden Draw jeder gecachten Karte (zehntausende je Frame)
			const auto it = l->statics.find(&geom);
			if (it == l->statics.end() && IsDynamic(geom)) {
				if (diag) {
					g_drawnDynamic.fetch_add(1, std::memory_order_relaxed);
				}
				return false;
			}
			if (it == l->statics.end()) {
				// neu im Lichtradius: zusaetzlich zeichnen, der Cache bleibt gueltig (zu viele -> neu aufbauen)
				l->extras.insert(&geom);
				if (diag) {
					g_drawnExtra.fetch_add(1, std::memory_order_relaxed);
				}
				return false;
			}
			if (!SameGeometryIdentity(it->second, geom)) {
				// Die Adresse wurde wiederverwendet: alter Cache-Eintrag gehoert nicht mehr zu diesem Mesh.
				l->broken = true;
				l->extras.insert(&geom);
				return false;
			}
			const auto frame = g_frame.load(std::memory_order_relaxed);
			if (it->second.seen != frame) {
				it->second.seen = frame;
				++l->matched;
			}
			if (MeshMoved(it->second.pose, geom.world)) {
				l->promoted.insert(&geom);  // bewegt sich -> ab jetzt immer neu zeichnen; alter Schatten steckt im Cache
				RecordMover(geom);
				l->broken = true;
				return false;
			}
		} catch (...) {
			return false;
		}
		if (Config::analysis.load(std::memory_order_relaxed)) {
			g_saved.fetch_add(1, std::memory_order_relaxed);
		}
		return true;
	}
	}

	void OnFrame()
	{
		if (!g_installed) {
			return;
		}
		const auto frame = g_frame.fetch_add(1, std::memory_order_relaxed) + 1;
		g_mainThreadId.store(::GetCurrentThreadId(), std::memory_order_relaxed);
		g_onFrameSeen.store(true, std::memory_order_relaxed);
		g_presentsSinceFrame = 0;
		g_stalled.store(false, std::memory_order_relaxed);  // bis 1.0.60 erst beim naechsten Present zurueckgesetzt
		g_sliceUseCount = 0;
		const bool enabled = g_drawFilter && Config::lightShadowCache.enabled && Config::masterEnabled.load(std::memory_order_relaxed) && !Occlusion::BottledBlocksLightCache();

		// 1. letzten Frame auswerten
		for (auto& l : g_lights) {
			if (!l.light.load(std::memory_order_relaxed)) {
				continue;
			}
			const auto mode = static_cast<Mode>(l.mode.load(std::memory_order_relaxed));
			if (l.unsupported) {
				++g_win.unsupported;
			}
			if ((mode == Mode::kBuild || mode == Mode::kCached) && l.drawn) {
				std::scoped_lock lock(l.lock);
				if (mode == Mode::kBuild) {
					const std::uint32_t allMaps = l.camCount > 0 && l.camCount <= kMaxCams ? (1u << l.camCount) - 1 : 0;
					l.valid = l.built && allMaps != 0 && l.drawnMask == allMaps && !l.statics.empty() && !l.unsupported && !l.uncovered;
					if (l.valid) {
						l.failCount = 0;
					} else {
						l.failCount = std::min(l.failCount + 1, 6u);
						l.retryAt = frame + (60u << l.failCount);  // 2 s, 4 s ... bis ~64 s Pause bis zum naechsten Versuch
					}
					++g_frameBuilds;
					if (l.uncovered) {
						++g_win.buildFailed;
					}
					++g_win.builds;
				} else if (DebugMode() != 1 && DebugMode() != 3) {  // Pruef-Modi 1/3: nie neu aufbauen
					if (l.broken) {
						++g_win.promoted;
						l.valid = false;
					} else if (l.matched != l.statics.size()) {
						++g_win.removed;  // ein Unbewegliches fehlt (weggenommen, Tuer geoeffnet ...) -> Geisterschatten
						l.valid = false;
					} else if (l.extras.size() > kMaxExtras) {
						++g_win.extraFull;
						l.valid = false;
					}
				}
				l.broken = false;
				l.matched = 0;
			}
			l.drawn = false;
			l.drawnMask = 0;
			l.built = false;
			l.uncovered = false;
		}

		// 2. Modus je Licht fuer diesen Frame
		const auto ssn = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		if (ssn) {
			auto& data = ssn->GetRuntimeData();
			for (const auto& lightPtr : data.activeShadowLights) {
				const auto light = lightPtr.get();
				if (!light || light == data.sunShadowDirLight) {
					continue;
				}
				const auto& descs = light->GetRuntimeData().shadowmapDescriptors;
				if (descs.empty() || descs.size() > kMaxCams) {
					continue;
				}
				LightState* l = FindByLight(light);
				if (!l) {
					for (auto& slot : g_lights) {
						if (!slot.light.load(std::memory_order_relaxed)) {
							slot.camCount = 0;
							slot.stableFrames = 0;
							slot.failCount = slot.retryAt = 0;
							slot.valid = slot.unsupported = false;
							slot.built = slot.drawn = false;
							slot.drawnMask = 0;
							slot.light.store(light, std::memory_order_relaxed);
							l = &slot;
							break;
						}
					}
					if (!l) {
						continue;  // voll: dieses Licht normal zeichnen
					}
				}
				l->lastSeen = frame;
				const auto  niLight = light->light.get();
				const float radius = niLight ? niLight->GetLightRuntimeData().radius.x : 0.0f;
				bool        moved = descs.size() != l->camCount || std::abs(radius - l->radius) > kMoveEpsilon;
				for (std::uint32_t i = 0; i < descs.size(); ++i) {
					const auto cam = descs[i].camera.get();
					if (!cam) {
						moved = true;
						continue;
					}
					if (l->cams[i].load(std::memory_order_relaxed) != cam || PoseChanged(cam->world, l->pose[i])) {
						moved = true;
					}
					l->pose[i] = cam->world;
					l->cams[i].store(cam, std::memory_order_relaxed);
				}
				for (std::uint32_t i = static_cast<std::uint32_t>(descs.size()); i < kMaxCams; ++i) {
					l->cams[i].store(nullptr, std::memory_order_relaxed);
				}
				l->camCount = static_cast<std::uint32_t>(descs.size());
				l->radius = radius;
				if (moved) {
					if (l->valid) {
						++g_win.lightMoved;
					}
					l->stableFrames = 0;
					InvalidateCache(*l);
				} else {
					++l->stableFrames;
				}
				Mode mode = Mode::kNormal;
				if (enabled && !l->unsupported) {
					if (l->valid) {
						mode = Mode::kCached;
					} else if (l->stableFrames >= kStableFrames && frame >= l->retryAt && (!g_prevOwner || g_prevOwner == l)) {
						// erst die vollstaendige Karte sichern (kWait), im Frame danach aufbauen (kBuild) - Figuren fehlen dann
						// nicht, sichtbar ist fuer ein Bild der Stand des Vorframes
						const auto prev = static_cast<Mode>(l->mode.load(std::memory_order_relaxed));
						if (prev == Mode::kWait && l->prebuilt) {
							mode = Mode::kBuild;
							ClearSets(*l);
						} else {
							mode = Mode::kWait;
						}
						l->prebuilt = false;
					}
				}
				if (mode == Mode::kWait || mode == Mode::kBuild) {
					g_prevOwner = l;  // Vorframe-Kopie gehoert bis zum Ende des Aufbaus diesem Licht
				} else if (g_prevOwner == l) {
					g_prevOwner = nullptr;
				}
				if (mode != Mode::kCached) {
					g_win.normalMaps += descs.size();
				} else {
					g_win.cachedMaps += descs.size();
				}
				l->mode.store(static_cast<int>(mode), std::memory_order_relaxed);
			}
		}
		// Lichter, die gerade nicht aktiv sind: normal; lange nicht gesehen oder Cache aus -> freigeben
		for (auto& l : g_lights) {
			if (l.light.load(std::memory_order_relaxed) && l.lastSeen != frame) {
				l.mode.store(static_cast<int>(Mode::kNormal), std::memory_order_relaxed);
				if (g_prevOwner == &l) {
					g_prevOwner = nullptr;
				}
				if (frame - l.lastSeen > 180 || !enabled) {  // ~3 s: Kopien kosten je Licht 2 Ebenen VRAM
					Drop(l);
				}
			} else if (l.light.load(std::memory_order_relaxed) && !enabled) {
				Drop(l);
			}
		}
		if (!enabled && g_prevTex) {
			g_prevTex->Release();
			g_prevTex = nullptr;
			g_prevW = g_prevH = g_prevFormat = 0;
			g_prevOwner = nullptr;
		}
		++g_win.frames;
		// Ziel-Diagnose: alle ~5 s zwei Frames lang jede Schattenkarte protokollieren
		if (g_targetDiagLeft > 0) {
			--g_targetDiagLeft;
		} else if (Config::analysis.load(std::memory_order_relaxed) && !enabled && ++g_targetDiagFrame % 300 == 0) {  // nur ohne Cache (umgeht ihn)
			g_targetDiagLeft = 2;
		}
	}

	void OnPresent() noexcept
	{
		g_onFrameSeen.store(false, std::memory_order_relaxed);
		g_stalled.store(++g_presentsSinceFrame >= 2, std::memory_order_relaxed);
	}

	std::uint32_t TakeFrameBuilds() noexcept
	{
		return std::exchange(g_frameBuilds, 0u);
	}

	void Reset()
	{
		for (auto& l : g_lights) {
			if (l.light.load(std::memory_order_relaxed)) {
				Drop(l);
			}
		}
	}

	void Report()
	{
		if (!g_installed || g_win.frames == 0) {
			return;
		}
		auto&        w = g_win;
		const double f = static_cast<double>(w.frames);
		logger::info("[LightCache] {} (test mode {}) | maps/frame from cache {:.1f}, drawn normally {:.1f} | builds/frame {:.3f} | meshes/frame saved {:.0f}, still drawn: moving {:.0f}, added {:.0f} | "
					 "rebuilds: light moved {}, mesh removed {}, mesh started moving {}, too many added {} | failed {}, lights not supported {:.1f} (shared slice {}) | draws outside filter {}",
			Config::lightShadowCache.enabled ? "ON" : "OFF", DebugMode(), w.cachedMaps / f, w.normalMaps / f, w.builds / f, g_saved.exchange(0) / f, g_drawnDynamic.exchange(0) / f,
			g_drawnExtra.exchange(0) / f, w.lightMoved, w.removed, w.promoted, w.extraFull, w.buildFailed, w.unsupported / f, std::exchange(g_sliceShared, 0u), w.uncoveredDraws);
		std::scoped_lock lock(g_moverLock);
		for (const auto& [name, count] : g_movers) {
			logger::info("[LightCache]   started moving: {}x {}", count, name);
		}
		g_movers.clear();
		w = {};
	}
}
