cmake_minimum_required(VERSION 3.25)

project(
	SPS
	VERSION 1.0.80
	LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# CommonLibSSE-NG als Submodul, keine Tests. Zwei getrennte Builds aus demselben Code:
#  - Standard (Preset "release"): SE + AE
#  - VR (Preset "vr", -DSPS_VR=ON): nur Skyrim VR 1.4.15 - eigene DLL/eigenes Nexus-Paket, damit VR-Aenderungen
#    die funktionierende SE/AE-Version nicht beruehren
option(SPS_VR "Build fuer Skyrim VR" OFF)
#  - Nur Textur-Streaming (Preset "textures", -DSPS_TEXTURES_ONLY=ON): SE + AE, gleiche SPS.dll/SPS.ini, aber nur Textur-Streaming
#    installiert (eigene Nexus-Datei fuer alle, die nur das wollen; ersetzt die volle Version, nicht zusaetzlich)
option(SPS_TEXTURES_ONLY "Nur Textur-Streaming" OFF)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
if(SPS_VR)
	set(ENABLE_SKYRIM_SE OFF CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_AE OFF CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_VR ON CACHE BOOL "" FORCE)
else()
	set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)
endif()
add_subdirectory(extern/CommonLibSSE-NG EXCLUDE_FROM_ALL)
include(extern/CommonLibSSE-NG/cmake/CommonLibSSE.cmake)  # add_commonlibsse_plugin() - beim Source-Build nicht automatisch geladen

add_commonlibsse_plugin(
	${PROJECT_NAME}
	NAME "SPS"
	AUTHOR "dnai92"
	USE_ADDRESS_LIBRARY
	SOURCES
		src/main.cpp
		src/Features.cpp
		src/Hooks.cpp
		src/Hotkey.cpp
		src/InstancingAnalysis.cpp
		src/LightGather.cpp
		src/LightShadowCache.cpp
		src/EngineTimers.cpp
		src/TextureStream.cpp
		src/RenderLock.cpp
		src/TexturesOnlyStubs.cpp
		src/Menu.cpp
		src/Config.cpp
		src/DetourHelper.cpp
		src/GpuMemory.cpp
		src/GpuTimer.cpp
		src/WaitProbe.cpp
		src/InstancedDraw.cpp
		src/Occlusion.cpp
		src/OcclusionGpu.cpp
		src/FarShadowGpu.cpp
		src/ShadowCulling.cpp
		src/Stats.cpp
)

# Tracy direkt aus dem Submodul (v0.14.1 - Profiler-GUI muss dieselbe Version haben).
# ON_DEMAND: kein Overhead/Speicher, solange kein Profiler verbunden ist.
# NO_CRASH_HANDLER: Crash Logger nicht in die Quere kommen.
target_include_directories(${PROJECT_NAME} PRIVATE src extern/tracy/public)
# Nur fuer Entwickler-Builds (-DSPS_TRACY=ON): Tracy oeffnet einen Netzwerk-Port und sendet Broadcasts ins lokale Netz
# (Firewall-Abfrage bei Nutzern, 1.0.3). Ohne TRACY_ENABLE sind alle Tracy-Makros leer.
option(SPS_TRACY "Tracy-Profiler einbauen (Entwicklung)" OFF)
target_compile_definitions(${PROJECT_NAME} PRIVATE TRACY_ON_DEMAND TRACY_NO_CRASH_HANDLER NOMINMAX)
target_compile_definitions(${PROJECT_NAME} PRIVATE SPS_VERSION="${PROJECT_VERSION}")
if(SPS_VR)
	target_compile_definitions(${PROJECT_NAME} PRIVATE SPS_VR=1)
endif()
if(SPS_TEXTURES_ONLY)
	target_compile_definitions(${PROJECT_NAME} PRIVATE SPS_TEXTURES_ONLY=1)
	# Code der anderen Funktionen gar nicht erst mitbauen (nicht nur nicht aufrufen): globale Initialisierungen hielten ihn sonst
	# trotz /OPT:REF in der DLL. Kleinere DLL, weniger Angriffsflaeche fuer Virenscanner-Heuristiken (Nexus: Malwarebytes, 1.0.75)
	set_source_files_properties(
		src/InstancingAnalysis.cpp src/LightGather.cpp src/LightShadowCache.cpp src/EngineTimers.cpp src/GpuTimer.cpp
		src/WaitProbe.cpp src/InstancedDraw.cpp src/Occlusion.cpp src/OcclusionGpu.cpp src/FarShadowGpu.cpp src/ShadowCulling.cpp
		PROPERTIES HEADER_FILE_ONLY ON)
endif()
if(SPS_TRACY)
	# Nur Profiling-Builds kompilieren den Tracy-Client und linken Winsock.
	# Release/VR/Textures bleiben ohne Tracy- und Netzwerk-Code.
	target_sources(${PROJECT_NAME} PRIVATE extern/tracy/public/TracyClient.cpp)
	target_compile_definitions(${PROJECT_NAME} PRIVATE TRACY_ENABLE TRACY_ONLY_LOCALHOST TRACY_NO_BROADCAST)
	target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE dbghelp)
target_precompile_headers(${PROJECT_NAME} PRIVATE src/PCH.h)
# Microsoft Detours (wie Community Shaders) - fuer Funktionen, die CS bereits per Detours umleitet
find_path(DETOURS_INCLUDE_DIRS "detours/detours.h" REQUIRED)
find_library(DETOURS_LIBRARY detours REQUIRED)
target_include_directories(${PROJECT_NAME} PRIVATE ${DETOURS_INCLUDE_DIRS})
target_link_libraries(${PROJECT_NAME} PRIVATE ${DETOURS_LIBRARY})
set_source_files_properties(src/DetourHelper.cpp src/GpuMemory.cpp src/GpuTimer.cpp src/WaitProbe.cpp src/InstancedDraw.cpp src/OcclusionGpu.cpp src/FarShadowGpu.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

set_source_files_properties(extern/tracy/public/TracyClient.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS "/W0")
target_compile_options(${PROJECT_NAME} PRIVATE /W4 /permissive- /utf-8)

# DLL verweist nur auf den PDB-Dateinamen (liegt neben der DLL) -> laufendes Skyrim sperrt nicht die Build-PDB
target_link_options(${PROJECT_NAME} PRIVATE "/PDBALTPATH:%_PDB%")
# Ungenutzten Code entfernen: RelWithDebInfo linkt sonst mit /INCREMENTAL ohne /OPT:REF, dann bleiben alle Windows-Wrapper
# aus CommonLib (REX/W32.cpp) samt Importen in der DLL - CreateRemoteThread, WriteProcessMemory, VirtualAllocEx, CreateProcess
# liessen Malwarebytes ("Malware.AI") anschlagen, obwohl SPS sie nie aufruft. Ohne /OPT:ICF (zusammengelegte gleiche Funktionen
# wuerden gleiche Hook-Rumpfe auf eine Adresse legen).
target_link_options(${PROJECT_NAME} PRIVATE /OPT:REF /INCREMENTAL:NO)
