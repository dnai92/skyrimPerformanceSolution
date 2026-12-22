#pragma once

// Einstellungen aus Data\SKSE\Plugins\SPS.ini (fehlende Werte -> Defaults)
namespace Config
{
	// Hauptschalter (Taste, siehe Hotkey) - wirkt auf ALLE Culling-Funktionen, unabhaengig von den einzelnen bEnabled
	inline std::atomic<bool>          masterEnabled{ true };
	inline bool                       engineProbes = false;  // nur INI, nur beim Start: WaitProbe + Engine-Zeitmessung (Entwickler)
	inline std::atomic<bool>          analysis{ false };  // Diagnose-Auswertungen (Instancing-Analyse, Decal-/Culled-Listen, Kamera-Zaehler). Kosten Hauptthread-Zeit -> Standard AUS
	inline std::atomic<std::uint32_t> toggleKey{ 0xC9 };  // DirectInput-Scancode, 0xC9 = Bild auf (Page Up)
	// Verdeckte Objekte weglassen (seit 1.0.68 Standard AN, vorher Beta). [Occlusion] bCull und die Stellschrauben werden im Menue
	// gespeichert. Messen und Tiefenquelle (0 = Kopie nach dem Tiefenvorpass, 1 = Haupt-Tiefenpuffer) sind Diagnose
	// auf der Debug-Seite, nur fuer die laufende Sitzung.
	inline std::atomic<bool>          occlusionProbe{ false };
	inline std::atomic<std::uint32_t> occlusionDepthSource{ 0 };
	inline std::atomic<bool>          occlusionCull{ true };
	inline std::atomic<float>         occlTurnDeg{ 2.0f };       // Weglassen pausiert ab dieser Drehung seit dem Tiefenbild
	inline std::atomic<float>         occlMoveUnits{ 64.0f };    // ... oder ab dieser Bewegung
	inline std::atomic<float>         occlMarginPct{ 2.0f };     // Sicherheitsabstand hinter der Verdeckung in %
	inline std::atomic<float>         occlMarginUnits{ 16.0f };  // ... plus feste Einheiten
	inline std::atomic<std::uint32_t> occlStreak{ 2 };           // so viele Tiefenbilder hintereinander verdeckt
	inline std::atomic<std::uint32_t> occlMaxTiles{ 4096 };      // groessere Objekte werden nicht geprueft
	inline std::atomic<bool>          occlSkipSkinned{ true };   // Figuren nie weglassen
	// Tiefenbild in die Kamera des aktuellen Frames umrechnen (Hi-Z-Pyramide, Hilfsthread): weglassen auch beim Drehen und
	// Laufen. false = alter Weg (Kachel-Scan im alten Bild, Pause ab occlTurnDeg/occlMoveUnits)
	inline std::atomic<bool>          occlReproject{ true };
	// Bottled Shaders hat eine eigene HiZ-Verdeckung - beide zusammen pruefen jedes Objekt doppelt. Ist sie aktiv, bleibt
	// unsere aus, ausser hier erlaubt.
	inline std::atomic<bool>          occlAllowWithBottled{ false };
	// Verdeckte Objekte erst beim einzelnen Draw des Hauptbilds weglassen (1.0.65). Bis 1.0.64 meldete SPS sie gar nicht erst
	// beim Spiel an (leere Pass-Liste) - Verdacht auf den Licht-Absturz bei Markarth (Nexus). false = alter Weg (nur Vergleich)
	inline std::atomic<bool>          occlDrawFilter{ true };

	// Regel fuer das Kleinobjekt-Culling in einer Schattenkarte. Ein Mesh wird verworfen, wenn ALLE Bedingungen zutreffen.
	struct CullRule
	{
		bool          enabled = true;
		std::uint32_t minCascade = 1;         // nur Sonne: Kaskaden darunter bleiben unangetastet
		float         minDistance = 1500.0f;  // naeher an der Kamera -> immer Schatten
		float         maxRadius = 150.0f;     // groessere Objekte -> immer Schatten
		float         minAngularSize = 0.035f; // Radius/Distanz darunter -> kein Schatten mehr
		bool          skipSkinned = true;     // Charaktere/Kreaturen nie cullen
	};

	inline CullRule shadowCulling;                                               // Sonne [ShadowCulling]
	// Sonnenschatten, die das Sichtfeld nicht erreichen koennen, weglassen - ZURUECKGESTELLT (1.0.17): ganze Knoten mit
	// NPCs wurden wegen veralteter Figuren-Huellen weggelassen (fehlende NPC-Schatten mitten im Bild), einzelne Meshes
	// bringen nur 2-25 pro Frame. Code 1.0.62 entfernt.
	inline std::atomic<float> sunMinElevation{ 10.0f };  // Sonne tiefer (Grad) -> kein Sonnen-Culling (lange Schatten) [ShadowCulling] fMinSunElevation
	inline CullRule pointLightCulling{ true, 0, 1000.0f, 150.0f, 0.035f, true };  // Punktlichter [PointLightShadowCulling]
	// Innenraeume werden fast nur von Punktlichtern beleuchtet -> fehlende Schatten fallen dort auf (Drachenfeste)
	inline std::atomic<bool> pointLightInteriors{ false };  // [PointLightShadowCulling] bInteriors
	inline CullRule depthPrepassCulling{ false, 0, 1500.0f, 200.0f, 0.025f, true }; // Tiefenvorpass [DepthPrepassCulling]

	struct SkylightingCulling
	{
		bool  enabled = true;
		float minRadius = 128.0f;  // Community Shaders nimmt selbst nur Objekte ab Radius 32 auf
	};
	inline SkylightingCulling skylightingCulling;

	// Hauptszene: winzige, weit entfernte Objekte gar nicht zeichnen (standardmaessig AUS - Aufploppen moeglich)
	inline CullRule mainViewCulling{ false, 0, 3000.0f, 100.0f, 0.002f, true };  // [MainViewCulling]

	struct DecalCulling
	{
		bool  enabled = true;
		float maxDistance = 1500.0f;  // Decals (Fussabdruecke, Blut, Schmutz) weiter weg werden nicht gezeichnet
		float maxRadius = 32.0f;      // nur kleine Decals (Fussabdruecke ~22); groesser traf Putz-/Steinflecken an Mauern
	};
	inline DecalCulling decalCulling;

	// Ruhige ferne Sonnenkaskade (laeuft mit dem Cache der fernen Kaskade): Lage, Ausschnitt und Tiefenbereich aendern
	// sich nur noch in Schritten statt in jedem Frame (Engine passt sie sonst laufend an Blick und Sonne an)
	struct StableCascade
	{
		float maxAngleDeg = 0.05f;    // Sonnenrichtung erst nachfuehren, wenn sie um mehr als diesen Winkel abweicht (0,15 = sichtbare Spruenge)
		// Reserven klein halten: der Tiefen-Versatz der Engine (Shadow Bias) waechst mit Tiefenbereich und Texelgroesse -
		// mit ~1,4x groesserem Ausschnitt/Bereich fehlten kurze Schatten (Dachueberstand auf Hauswand, Test 1.0.10)
		// Auch 1,1x sind zu viel: Community Shaders bemisst weiche Schatten am Tiefenabstand relativ zum Bereich der
		// Kaskade - jede Vergroesserung macht kurze Schatten blasser (Diagnose-Modi 4-7). Deshalb nur winzige Toleranzen:
		// festgehalten wird nur gegen das Zittern der Engine-Werte im Stand.
		float extentStep = 64.0f;     // Ausschnitt-Groesse in diesen Schritten (Einheiten)
		float extentFactor = 1.0f;    // Ausschnitt = (Engine-Ausschnitt + margin) * Faktor
		float margin = 48.0f;         // Spielraum um den Engine-Ausschnitt, bevor neu ausgerichtet wird
		float depthStep = 64.0f;      // Tiefen-Spielraum je Seite (Einheiten)
	};
	inline StableCascade stableCascade;  // [ShadowStableCascade]

	// Cache der fernen Sonnenkaskade (Beta): ruhige Projektion (stableCascade), unbewegliche Schattenwerfer der
	// fernen Kaskade einmal je Ausrichtung zeichnen und zwischenspeichern, sonst nur Figuren/Bewegliches
	struct FarShadowCache
	{
		bool enabled = false;           // Standard AUS (optional)
		bool allowWithBottled = false;  // trotz Bottled Shaders (sonst aus, wie der Licht-Cache)
		// Baeume im Wind ab dieser Entfernung wie Unbewegliches zwischenspeichern (0 = nie). Test 1.0.71 im Wald: fast alle
		// Baeume der fernen Kaskade stehen weiter als 4000 Einheiten, wo Skyrim sie nicht mehr bewegt; selbst 250 ohne Fehler
		float treeStillFrom = 2000.0f;
	};
	inline FarShadowCache farShadowCache;  // [FarShadowCache]

	// Instancing der Sonnenschatten (Schritt 2): gleiche einfache Meshes eines Batches in einem Draw Call
	struct ShadowInstancing
	{
		bool          enabled = false;        // im Markt-Test nur ~0,1 ms; ab 1.0.6 Standard aus (zeichnet selbst - Flackern auf GOG gemeldet)
		bool          verify = false;         // Pruefmodus: Engine zeichnet alles, Instanzen werden ZUSAETZLICH gezeichnet
		float         debugOffsetZ = 0.0f;    // Pruefmodus: Instanzen um diesen Wert nach oben versetzen (sichtbarer Beweis)
		std::uint32_t technique = 0xC046;     // erste Technik der Liste (Kompatibilitaet)
		std::array<std::uint32_t, 16> techniques{ 0xC046, 0xC045 };  // erlaubte Utility-Techniken (Shadowmap ohne Alpha-Test)
		std::uint32_t techniqueCount = 2;
		bool          allowTwoSided = false;  // zweiseitige Meshes (anderer Rasterizer-Zustand) mit instanzieren
		std::uint32_t minGroup = 2;           // ab so vielen gleichen Meshes pro Batch
		std::uint32_t debugMode = 0;          // Diagnose: 1 = Flush ohne Draw-Aufrufe (nur Zustand), 2 = gar kein Flush, 3 = nur sammeln/zaehlen
	};
	inline ShadowInstancing shadowInstancing;  // [ShadowInstancing]

	// Schatten entfernter Charaktere/Kreaturen (geskinnte Meshes: Koerper, Kleidung, Haare) weglassen
	struct ActorShadowCulling
	{
		bool  enabled = true;
		float minDistance = 3500.0f;  // ab dieser Entfernung zur Kamera (~50 m)
		static constexpr float kMinAllowed = 2100.0f;  // nie unter ~30 m (Nutzerwunsch)
		bool  pointLights = true;      // auch in Punktlicht-Schatten (Fackeln)
	};
	inline ActorShadowCulling actorShadowCulling;  // [ActorShadowCulling]

	// Kleine Figurenteile (Ringe, Ohrringe, Augen, Zaehne, kleine Ruestungsteile) werfen ab einer Entfernung keinen
	// Schatten mehr. Weggelassen wird erst beim einzelnen Schatten-Draw (eingesammelt wird alles) - nur AE.
	struct ActorPartShadowCulling
	{
		bool  enabled = true;         // seit 1.0.69 Standard AN
		float maxRadius = 8.0f;       // nur Teile mit kleinerem Begrenzungsradius (Einheiten)
		float minDistance = 500.0f;   // ab dieser Entfernung zur Kamera (~7 m)
	};
	inline ActorPartShadowCulling actorPartShadowCulling;  // [ActorPartShadowCulling]


	// Licht-Geometrie-Zuordnung dynamischer Punktlichter nicht in jedem Frame neu berechnen (siehe LightGather.h)
	struct LightGather
	{
		bool  enabled = true;
		float minMove = 8.0f;           // Licht muss sich mindestens so weit bewegt haben (Spielereinheiten) ...
		float minRadiusChange = 16.0f;  // ... oder der Radius sich so stark geaendert haben ...
		float maxAgeMs = 500.0f;        // ... oder die letzte Suche so lange her sein (500 im Test unauffaellig)
	};
	inline LightGather lightGather;  // [LightGatherThrottle]

	// Ganze Teilbaeume (Knoten samt Inhalt) im Culling-Durchlauf ueberspringen, wenn schon die Huelle des Knotens
	// die jeweilige Culling-Regel erfuellt - Ergebnis identisch, spart den Besuch aller Kinder.
	struct SubtreePruning
	{
		bool enabled = true;
		bool sun = true;      // Sonnen-/Mondschatten
		bool point = false;   // Punktlicht-Schatten: verdunkelte im Test beleuchtete Flaechen (Durchlauf sammelt wohl auch Beleuchtete)
		bool precip = true;   // Niederschlags-/Skylighting-Verdeckungskarte
	};
	inline SubtreePruning subtreePruning;  // [SubtreePruning]

	// Texture Streaming (siehe TextureStream.h)
	struct TextureStream
	{
		bool        enabled = true;       // Stufe 1: ferne Texturen im VRAM verkleinern / bei Annaeherung neu laden
		bool        analysis = false;     // ausfuehrlicher 10-s-Bericht im Log (sonst eine Zeile pro Minute)
		bool        loadReduced = true;   // Stufe 3: gemerkte Groesse schon beim Laden anwenden
		// Mit Texture Downscaler (TextureDownscaler.dll) bleibt das Streaming aus, solange das nicht ausdruecklich erlaubt ist:
		// alle Meldungen schwarzer Texturen (1.0.63-1.0.65) hatten Texture Downscaler, sie begannen, sobald SPS verkleinerte
		bool        allowWithDownscaler = false;
		bool        budgetMode = true;    // nur verkleinern, wenn der VRAM knapp wird (Windows-Budget des Prozesses)
		// Fester Puffer statt Prozent (1.0.47): Spruenge (Tueren, neue Zellen, Umdrehen) sind unabhaengig von der Kartengroesse
		// etwa 0,5-1,5 GB - mit 85 % blieben auf 24-GB-Karten 3,6 GB ungenutzt
		float       reserveMB = 1024.0f;   // verkleinern, sobald weniger als so viel VRAM (vom Windows-Budget) frei ist
		bool        refill = true;         // Budget-Modus: VRAM wieder auffuellen (verkleinerte Texturen voll laden), wenn Platz ist
		float       refillGapMB = 1024.0f; // ... sobald so viel mehr als der Puffer frei ist
		// Alte Prozent-Werte aus SPS_User.ini (fBudgetStartPct/fRefillGapPct): beim ersten bekannten Budget in MB umgerechnet
		float       legacyStartPct = -1.0f;
		float       legacyGapPct = -1.0f;
		float       ramCacheMB = 1024.0f; // RAM-Puffer fuer neu geladene Texturdaten (0 = aus)
		float       safetyFactor = 2.0f;  // benoetigte Aufloesung = Bildschirmgroesse x Faktor
		float       minEdge = 1024.0f;    // nie unter diese Kantenlaenge verkleinern (Zweierpotenz)
		float       maxEdge = 0.0f;       // Obergrenze fuer alle gestreamten Texturen (1024/2048/4096/8192, 0 = keine)
		float       budgetMs = 0.4f;      // Zeit pro Frame fuer den Szenen-Durchlauf
		bool        streamClothing = false;    // Kleidung/Ruestung an Figuren verkleinern (Abstand ueber die Figur, nicht ihre Huelle)
		bool        streamCharacters = false;  // Koerper, Gesichter, Haare (textures/actors/character/) verkleinern
		std::string exclude = "interface\\,\\maps\\,mapmarker,\\lod\\,terrain\\,fonts\\,book,\\sky\\,effects\\,cubemaps\\";  // Pfadteile (kleingeschrieben), nie verkleinern
	};
	inline TextureStream textureStream;  // [TextureStream]

	// Schatten-Cache fester Lichter (siehe LightShadowCache.h)
	struct LightShadowCache
	{
		bool  enabled = true;   // 1.0.51-1.0.57 Beta/aus (Pulsieren mit Lux, behoben 1.0.56); Drachenfeste A/B: mit Verdeckung ~1 ms
		float debugMode = 0;    // Pruef-Modus: 1 nie neu aufbauen, 2 Aufbau ohne Vorframe-Karte, 3 zurueckkopieren + alles zeichnen
		// Mit Bottled Shaders flackerten Schatten in Innenraeumen (Nexus jimb111, 1.0.68: nur dieser Schalter) - dort aus,
		// ausser hier erlaubt
		bool allowWithBottled = false;
	};
	inline LightShadowCache lightShadowCache;  // [LightShadowCache]

	// Laedt SPS.ini (Vorgaben aus dem Mod-Paket) und darueber SPS_User.ini (Werte aus dem Menue im Spiel)
	void Load();

	// Atomarer Snapshot von TextureStream::exclude; Load() darf auch vom Present-Thread kommen.
	std::shared_ptr<const std::string> ExcludeSnapshot();

	// Prueft (alle ~2 s, Main-Thread) ob eine der INIs geaendert wurde und laedt sie dann neu.
	// Schreibt ausserdem vorgemerkte Menue-Aenderungen in SPS_User.ini.
	void ReloadIfChanged();

	// Aus dem Present-Hook: ReloadIfChanged, wenn der normale Aufruf (PlayerCharacter::Update) seit 1 s fehlt -
	// Hauptmenue, pausiertes Spiel. Sonst gingen dort geaenderte Einstellungen und "Standard laden" verloren.
	void ReloadIfIdle();

	// Menue: Werte wurden direkt geaendert -> beim naechsten ReloadIfChanged in SPS_User.ini speichern
	void MarkDirty() noexcept;

	// Menue: eine SPS-Seite wurde in diesem Frame gezeichnet. Ist das Menue danach zu, wird sofort gespeichert
	// (sonst gingen Aenderungen verloren, wenn das Spiel direkt nach dem Einstellen beendet wird - Nexus merrorlagi 1.0.73)
	void NoteMenuFrame() noexcept;

	// Menue: SPS_User.ini loeschen und die Vorgaben aus SPS.ini neu laden (beim naechsten ReloadIfChanged)
	void RequestReset() noexcept;
}
