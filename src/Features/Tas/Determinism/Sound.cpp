#include "Features/Tas/Determinism/Internal.hpp"

#include "Event.hpp"
#include "Hook.hpp"
#include "Interface.hpp"
#include "Modules/Console.hpp"
#include "Modules/Engine.hpp"
#include "Modules/Server.hpp"
#include "Offsets.hpp"
#include "Utils.hpp"
#include "Utils/Memory.hpp"
#include "Utils/SDK.hpp"
#include "Variable.hpp"

#include <chrono>
#include <cstring>
#include <set>
#include <thread>

using namespace TasDeterminism;

// The sound system takes random numbers from the same stream as the server. So whatever changes which sounds play, or how
// they are mixed, changes the TAS.


// The DSP's state, which it keeps for the whole process

struct SavedDspCvar {
	ConVar *cvar;
	float value;
};

static constexpr int NUM_SAVED_DSP_CVARS = 7;
static constexpr const char *MIX_CVARS[] = {"dsp_mix_min", "dsp_mix_max", "dsp_db_min", "dsp_db_mixdrop", "room_type"};

static void(__cdecl *FreeDsps)();
static SavedDspCvar *g_savedDspCvars;  // FreeDsps saves these cvars, and the next mix restores them
static uint8_t *g_autoDspState;        // the automatic room DSP
static float *g_envelopeLastUpdate;    // the server's sound envelope controller

static float freshDspValue(const char *cvar) {
	if (!strcmp(cvar, "dsp_room")) return 1;
	if (!strcmp(cvar, "dsp_speaker")) return 50;
	if (!strcmp(cvar, "dsp_spatial")) return 40;
	if (!strcmp(cvar, "dsp_water")) return 14;
	return 0;
}

static void resetDsp() {
	FreeDsps();  // the next mix allocates the processors again, which draws 512 random numbers
	for (int i = 0; i < NUM_SAVED_DSP_CVARS; ++i) {
		auto &saved = g_savedDspCvars[i];
		if (saved.cvar) saved.value = freshDspValue(saved.cvar->m_pszName);
	}

	memset(g_autoDspState, 0, Offsets::AutoDsp_stateSize);
	for (auto name : MIX_CVARS) {
		Variable cvar(name);
		if (cvar.ThisPtr()) cvar.SetValue(cvar.ThisPtr()->m_pszDefaultValue);
	}

	*g_envelopeLastUpdate = 0;
}

ON_INIT {
	if (!Supported()) return;
	auto autoDsp = Memory::Scan(engine->Name(), Offsets::AutoDsp_initialisedSig);
	auto envelope = Memory::Scan(server->Name(), Offsets::SoundEnvelopeController_ctorSig, Offsets::SoundEnvelopeController_objectOff);
	FreeDsps = Memory::Scan<decltype(FreeDsps)>(engine->Name(), Offsets::FreeDsps);
	if (!autoDsp || !envelope || !FreeDsps) return ReportMissing("the sound DSP");

	g_autoDspState = Memory::Deref<uint8_t *>(autoDsp + 2) - Offsets::AutoDsp_initialised;
	g_envelopeLastUpdate = (float *)(Memory::Deref<char *>(envelope) + Offsets::SoundEnvelopeController_lastUpdate);
	g_savedDspCvars = Memory::Deref<SavedDspCvar *>((uintptr_t)FreeDsps + Offsets::FreeDsps_savedCvarsOff);
}

// Empties the wave data cache and resets the sound mixers. For example, the previous session can leave a mix layer on that
// makes other sounds quieter.
void TasDeterminism::FlushSoundSystems() {
	engine->ExecuteCommand("snd_async_flush; snd_soundmixer_flush", true);
	resetDsp();
}


// Sound operator entry matches: timed blocks ("do not start this sound again for some time") that a load does not clear

static constexpr int NUM_ENTRY_MATCHES = 32;

static uint8_t *g_sosSystem;
static uint8_t *g_sosSystemCreated;
static void(__rescall *ResetSosEntryMatch)(void *entry);  // what the engine calls when a block expires

static void freeSoundEntryMatches() {
	if (!(*g_sosSystemCreated & 1)) return;

	auto freeSlots = (uint32_t *)(g_sosSystem + Offsets::CSosOperatorSystem_entryMatchList);  // a bit per slot
	auto slots = (void **)(freeSlots + 1);
	for (int i = 0; i < NUM_ENTRY_MATCHES; ++i) {
		uint32_t bit = 1u << i;
		if (*freeSlots & bit || !slots[i]) continue;
		ResetSosEntryMatch(slots[i]);
		*freeSlots |= bit;
	}
}

ON_INIT {
	if (!Supported()) return;
	// CSosOperatorRandom::Execute calls the operator system's getter right after Plat_FloatTime. The getter is
	// mov eax, 1; test [created], eax; jnz ...; (create it); mov eax, system; ret
	auto call = Memory::Scan(engine->Name(), Offsets::CSosOperatorRandom_Execute_FloatTime, Offsets::CSosOperatorRandom_Execute_GetSoundOperatorSystemOff);
	auto getter = call ? Memory::Read<uint8_t *>(call) : nullptr;
	bool isGetter = getter && getter[0] == 0xB8 && getter[5] == 0x84 && getter[6] == 0x05 && getter[Offsets::GetSoundOperatorSystem_systemOff - 1] == 0xB8;
	ResetSosEntryMatch = Memory::Scan<decltype(ResetSosEntryMatch)>(engine->Name(), Offsets::ResetSosEntryMatch);
	if (!isGetter || !ResetSosEntryMatch) return ReportMissing("the sound operator system");

	g_sosSystem = Memory::Deref<uint8_t *>((uintptr_t)getter + Offsets::GetSoundOperatorSystem_systemOff);
	g_sosSystemCreated = Memory::Deref<uint8_t *>((uintptr_t)getter + Offsets::GetSoundOperatorSystem_createdOff);
}


// The sound listener. Only rendered frames move it and loads are not rendered, so without this the first sounds of a
// session are heard from the last view of the previous one.

struct AudioState_t {
	Vector m_Origin;
	QAngle m_Angles;
	bool m_bIsUnderwater;
};

static void resetSoundListener() {
	using _SetAudioState = void(__rescall *)(void *thisptr, const AudioState_t &state);
	auto SetAudioState = engine->engineClient->Original<_SetAudioState>(Offsets::SetAudioState);
	SetAudioState(engine->engineClient->ThisPtr(), AudioState_t{});
}

void TasDeterminism::ResetSoundState() {
	freeSoundEntryMatches();
	resetSoundListener();
}


// CPhysicsHook::m_impactSoundTime, which can mute the first impact sounds of a session
static float *g_impactSoundTime;

// The waves of a sound that has several: the game picks among those it has not played yet. From the reset load on, each
// sound has all its waves available the first time it is used.

struct SoundFile {
	unsigned short symbol;
	uint8_t gender;
	uint8_t available;
};

static bool g_resetWaves;
static std::set<const void *> g_wavesDone;  // the wave lists that were already reset, by address

extern Hook g_EnsureAvailableSlotsForGender_Hook;
DECL_DETOUR_T(void, EnsureAvailableSlotsForGender, SoundFile *waves, int count, int gender) {
	if (Enabled() && g_resetWaves && g_wavesDone.insert(waves).second) {
		for (int i = 0; i < count; ++i) waves[i].available = 1;
	}
	g_EnsureAvailableSlotsForGender_Hook.Disable();
	EnsureAvailableSlotsForGender(thisptr, waves, count, gender);
	g_EnsureAvailableSlotsForGender_Hook.Enable();
}
Hook g_EnsureAvailableSlotsForGender_Hook(EnsureAvailableSlotsForGender_Hook);

void TasDeterminism::SoundSessionEnd() {
	// Prerun restarts and map transitions keep both, as they do for a player
	if (LoadAfterResetPending()) return;
	g_resetWaves = ResetLoadPending();
	g_wavesDone.clear();
	if (ResetLoadPending()) *g_impactSoundTime = 0.0f;
}

// The impact sound timer advances during the load. First playbacks start with 0 on a map and with two ticks on a save.
void TasDeterminism::SoundSessionStart() {
	if (!InResetSession()) return;
	*g_impactSoundTime = StartsFromSave() ? 2 * *engine->interval_per_tick : 0.0f;
}

ON_INIT {
	if (!Supported()) return;
	auto PhysFrame = Memory::Scan(server->Name(), Offsets::PhysFrame);
	EnsureAvailableSlotsForGender = Memory::Scan<decltype(EnsureAvailableSlotsForGender)>(MODULE("soundemittersystem"), Offsets::EnsureAvailableSlotsForGender);
	if (!PhysFrame || !EnsureAvailableSlotsForGender) return ReportMissing("the sound slots");

	g_impactSoundTime = Memory::Deref<float *>(PhysFrame + Offsets::PhysFrame_m_bPausedOff) - 1;  // the float before m_bPaused
	g_EnsureAvailableSlotsForGender_Hook.SetFunc(EnsureAvailableSlotsForGender);
}


// Sound data is read by another thread, so the frame on which a sound is ready depends on the disk. With the cvar on, a
// load request only returns once the data has been read.

static constexpr auto SOUND_LOAD_TIMEOUT = std::chrono::seconds(10);

static Interface *g_waveDataCache;
static bool(__rescall *IsDataLoadCompleted)(void *thisptr, void *handle, bool *valid, bool *missing);

DECL_DETOUR_T(void *, AsyncLoadCache, const char *file, int size, int start, int flag) {
	void *handle = AsyncLoadCache(thisptr, file, size, start, flag);
	if (!Enabled() || !handle) return handle;

	auto startTime = std::chrono::steady_clock::now();
	while (true) {
		bool valid = false, missing = false;
		if (IsDataLoadCompleted(thisptr, handle, &valid, &missing) || !valid || missing) break;
		if (std::chrono::steady_clock::now() - startTime > SOUND_LOAD_TIMEOUT) {
			console->Warning("sar_rng_fix: sound %s took too long to load\n", file);
			break;
		}
		std::this_thread::yield();  // a sleep takes at least 1 ms on Windows
	}
	return handle;
}

ON_INIT {
	if (!Supported()) return;
	auto wavedatacache = Memory::Scan(engine->Name(), Offsets::wavedatacacheSig, Offsets::wavedatacacheOff);
	if (wavedatacache) g_waveDataCache = Interface::Create(Memory::DerefDeref<void *>(wavedatacache));
	if (!g_waveDataCache) return ReportMissing("the wave data cache");
	g_waveDataCache->Hook(AsyncLoadCache_Hook, AsyncLoadCache, Offsets::AsyncLoadCache);
	IsDataLoadCompleted = g_waveDataCache->Original<decltype(IsDataLoadCompleted)>(Offsets::IsDataLoadCompleted);
}

void TasDeterminism::UnhookSound() {
	Interface::Delete(g_waveDataCache);
	g_waveDataCache = nullptr;
}
