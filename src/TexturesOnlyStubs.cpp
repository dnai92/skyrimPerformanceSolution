// Nur im Textur-Build (SPS_TEXTURES_ONLY): Platzhalter fuer die wenigen Funktionen der nicht mitgebauten Teile, die der
// gemeinsame Code noch aufruft (Ereignisse beim Menue-/Ladebildschirm, Einstellungen, Statistik). Alle tun nichts.
#ifdef SPS_TEXTURES_ONLY

#	include "EngineTimers.h"
#	include "GpuTimer.h"
#	include "LightGather.h"
#	include "LightShadowCache.h"
#	include "Occlusion.h"
#	include "ShadowCulling.h"

namespace Occlusion
{
	void Reset() noexcept {}
	void NoteDoorMoving(RE::TESObjectREFR*, float) noexcept {}
}

namespace LightGather
{
	void Reset() {}
}

namespace LightShadowCache
{
	void          Reset() {}
	std::uint32_t TakeFrameBuilds() noexcept { return 0; }
}

namespace ShadowCulling
{
	void ResetWorld() noexcept {}
	void SetFarTreeStaticDistance(float) noexcept {}
}

namespace EngineTimers
{
	bool SkylightABRunning() noexcept { return false; }
	bool BetaABRunning() noexcept { return false; }
}

namespace GpuTimer
{
	Window Take() noexcept { return {}; }
}

#endif
