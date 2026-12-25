#include "Features/Tas/Determinism/Internal.hpp"

#include "Event.hpp"
#include "Features/Tas/TasPlayer.hpp"
#include "Hook.hpp"
#include "Interface.hpp"
#include "Modules/Client.hpp"
#include "Modules/Console.hpp"
#include "Modules/Engine.hpp"
#include "Modules/Server.hpp"
#include "Modules/Tier1.hpp"
#include "Offsets.hpp"
#include "Utils.hpp"
#include "Utils/Memory.hpp"
#include "Utils/SDK.hpp"
#include "Utils/SDK/UserCmd.hpp"
#include "Variable.hpp"

#include <cstdint>
#include <cstring>

extern "C" {
#include <libavutil/md5.h>
}

using namespace TasDeterminism;

// The random numbers. The engine seeds the uniform stream (RandomInt, RandomFloat) once, from the time at startup, and
// everything that runs before the first map starts draws from it. The physics engine has a seed of its own.

// Recorded on fresh launches
static constexpr float STARTUP_TIME = 1.88997054f;
static constexpr int MAP_START_DRAWS = 95289;
static constexpr int SAVE_START_DRAWS = 94777;

static void **g_uniformStream;  // &s_pUniformStream
static int *g_ivpSeed;
static Variable cl_predict;
static bool g_firstConnectPending;

// Called through the vtable, because RNGManip hooks the RandomSeed export
static void seedUniformStream(int seed) {
	Memory::VMT<void(__rescall *)(void *, int)>(*g_uniformStream, Offsets::UniformStream_SetSeed)(*g_uniformStream, seed);
}

static void drawRandomNumbers(int count) {
	auto RandomFloat = Memory::VMT<float(__rescall *)(void *, float, float)>(*g_uniformStream, Offsets::UniformStream_RandomFloat);
	for (int i = 0; i < count; ++i) RandomFloat(*g_uniformStream, 0.0f, 1.0f);
}

void TasDeterminism::ResetRandomState() {
	*g_ivpSeed = 1;

	uint32_t seed;
	memcpy(&seed, &STARTUP_TIME, sizeof seed);
	seedUniformStream((int)(seed & 0x7fffffff));
	drawRandomNumbers(StartsFromSave() ? SAVE_START_DRAWS : MAP_START_DRAWS);

	// Only the first load of a process executes the client's `cl_predict 0`, which draws random numbers, and only if
	// cl_predict still has its default value. The first load also makes the draws of firstConnectDraws.
	cl_predict.SetValue("1.0");
	g_firstConnectPending = true;
}

// The first load of a process draws 2 numbers for the client's connection challenge, at its first signon state or tick
static void firstConnectDraws() {
	if (!g_firstConnectPending) return;
	g_firstConnectPending = false;
	if (InStartSequence()) drawRandomNumbers(2);
}

ON_EVENT_P(PRE_TICK, 5000) {  // before anything else in the tick draws
	firstConnectDraws();
}

ON_INIT {
	if (!Supported()) return;
	cl_predict = Variable("cl_predict");
	if (!cl_predict.ThisPtr()) ReportMissing("cl_predict");

	auto ivp_rand = Memory::Scan(MODULE("vphysics"), Offsets::ivp_rand);
	if (!ivp_rand) return ReportMissing("ivp_rand");
	g_ivpSeed = Memory::Deref<int *>(ivp_rand + Offsets::ivp_rand_seedOff);

	auto RandomInt = Memory::GetSymbolAddress<uintptr_t>(Memory::GetModuleHandleByName(tier1->Name()), "RandomInt");
	auto streamOff = Offsets::RandomInt_s_pUniformStreamOff;
	if (!RandomInt || memcmp((void *)(RandomInt + streamOff - 2), "\x8B\x0D", 2)) return ReportMissing("s_pUniformStream");  // mov ecx, [s_pUniformStream]
	g_uniformStream = Memory::Deref<void **>(RandomInt + streamOff);
}


// The view. Only rendered frames write it and loads are not rendered, so without this a session starts with the last view
// of the previous one. The engine's view decides which sounds are muffled, the client's what its first frame shows.

struct MainView {
	Vector origin[2], forward[2], right[2], up[2];  // per split-screen slot
};

static MainView *g_mainView;
static CViewSetup *g_clientView;
static CViewSetup *g_clientCurrentView;

static void resetViewSetup(CViewSetup *view, float fov) {
	view->width = view->m_nUnscaledWidth = 0;
	view->height = view->m_nUnscaledHeight = 0;
	view->fov = fov;
	view->origin = {0, 0, 0};
	view->angles = {0, 0, 0};
	view->m_flAspectRatio = 0;
}

// To the values of a game that has not rendered a map yet
void TasDeterminism::ResetView() {
	for (int slot = 0; slot < 2; ++slot) {
		g_mainView->origin[slot] = {0, 0, 0};
		g_mainView->forward[slot] = {1, 0, 0};
		g_mainView->right[slot] = {0, -1, 0};
		g_mainView->up[slot] = {0, 0, 1};
	}

	resetViewSetup(g_clientView, 75);
	resetViewSetup(g_clientCurrentView, 0);
	g_clientCurrentView->fovViewmodel = 0;
	g_clientCurrentView->zNear = g_clientCurrentView->zNearViewmodel = 0;
	g_clientCurrentView->zFar = g_clientCurrentView->zFarViewmodel = 0;
}

ON_INIT {
	if (!Supported()) return;
	auto mainView = Memory::Scan(engine->Name(), Offsets::SetMainView_mainViewSig, Offsets::SetMainView_mainViewOff);
	auto getViewRenderCall = Memory::Scan(client->Name(), Offsets::GetViewRenderCallSig, 1);
	if (!mainView || !getViewRenderCall) return ReportMissing("the view");

	g_mainView = Memory::Deref<MainView *>(mainView);
	auto viewRender = Memory::Deref<uintptr_t>(Memory::Read(getViewRenderCall) + 1);  // mov eax, offset g_ViewRender; ret
	g_clientView = (CViewSetup *)(viewRender + Offsets::CViewRender_m_View);
	g_clientCurrentView = (CViewSetup *)(viewRender + Offsets::CViewRender_m_CurrentView);
}


// Pairs of entities that do not collide. The game stores them by address, and some entities leave their pairs behind when
// they are removed (a portal's clone of the player). A later entity at the same address then does not collide either, and
// which one that is differs between playbacks.

static void **g_EntityCollisionHash;

void TasDeterminism::OnEntityRemoved(void *ent) {
	if (!PlayingTas() || !ent || !*g_EntityCollisionHash) return;
	void *hash = *g_EntityCollisionHash;
	if (Memory::VMT<bool(__rescall *)(void *, void *)>(hash, Offsets::IsObjectInHash)(hash, ent)) {
		Memory::VMT<void(__rescall *)(void *, void *)>(hash, Offsets::RemoveAllPairsForObject)(hash, ent);
	}
}

ON_INIT {
	if (!Supported()) return;
	auto collisionHash = Memory::Scan(server->Name(), Offsets::EntityCollisionHashSig, Offsets::EntityCollisionHashOff);
	if (!collisionHash) return ReportMissing("g_EntityCollisionHash");
	g_EntityCollisionHash = Memory::Deref<void **>(collisionHash);
}


// Host ticks and command numbers count on across the loads of a process. For the TAS they are mapped to what they are in a
// first playback, which only depends on the length of the load. For a load of L host ticks, every recorded first playback
// has at its session start:
// - server tick = L + 57 (maps only)
// - host tick = L + 120
// - first command number = L - 3
static constexpr int SERVER_TICKS_BEFORE_LOAD = 57;
static constexpr int HOST_TICKS_BEFORE_LOAD = 120;
static constexpr int CMDNUM_BEFORE_LOAD = -3;

static constexpr int MAX_PLAYERS = 33;

static int g_signon1HostTick = -1;  // the host tick of signon state 1 of the last load
static int g_hostTickOffset;        // host tick - its value in a first playback
static bool g_hostTickOffsetValid;
static int g_firstCmdnum;  // the first command number of the reset session, in a first playback

static int hostTick() {
	int host = 0, server = 0, client = 0;
	engine->GetTicks(host, server, client);
	return host;
}

void TasDeterminism::OnSignonState(int state) {
	firstConnectDraws();
	if (state == 1 && InStartSequence()) g_signon1HostTick = hostTick();
}

// A save's server tick does not tell the length of its load, so it is counted
static int loadTicks() {
	if (!StartsFromSave()) return SessionStartTick() - SERVER_TICKS_BEFORE_LOAD;
	return g_signon1HostTick < 0 ? -1 : hostTick() - g_signon1HostTick + 1;
}

// When CheckStuck last ran. It does nothing until some time after that, so a time ahead of the TAS's host time would
// turn it off.
void TasDeterminism::ResetStuckTimers() {
	if (!server->g_GameMovement) return;
	auto stuckCheckTime = (char *)server->g_GameMovement->ThisPtr() + Offsets::CGameMovement_m_flStuckCheckTime;
	memset(stuckCheckTime, 0, sizeof(float[MAX_PLAYERS + 1][2]));
}

static void resetSessionStart() {
	int ticks = loadTicks();
	g_firstCmdnum = ticks + CMDNUM_BEFORE_LOAD;
	g_hostTickOffset = hostTick() - (ticks + HOST_TICKS_BEFORE_LOAD);
	g_hostTickOffsetValid = true;
	ResetStuckTimers();
}


// Host time, for CGameMovement::CheckStuck (which SAR runs on host time) and for the sound system. The sound system stores
// it as a float, so how long the game has been running changes the last bits of its time differences.

static Interface *g_soundServices;

static float firstPlaybackHostTime() {
	return (float)(hostTick() - g_hostTickOffset) * *engine->interval_per_tick;
}

float TasDeterminism::HostTime(float real) {
	return PlayingTas() && g_hostTickOffsetValid ? firstPlaybackHostTime() : real;
}

DECL_DETOUR_T(float, SoundHostTime) {
	if (!Enabled() || !g_hostTickOffsetValid) return SoundHostTime(thisptr);
	float tickRemainder = *(float *)((char *)engine->cl->ThisPtr() + Offsets::CClientState_m_tickRemainder);
	return firstPlaybackHostTime() + tickRemainder;
}

// For the rest of the reset load. At its level init, the load is 1 tick long so far.
void TasDeterminism::ResetHostTime() {
	g_hostTickOffset = hostTick() - (HOST_TICKS_BEFORE_LOAD + 1);
	g_hostTickOffsetValid = true;
}

void TasDeterminism::ForgetHostTime() {
	g_hostTickOffsetValid = false;
}

ON_INIT {
	if (!Supported()) return;
	auto soundServices = Memory::Scan(engine->Name(), Offsets::g_pSoundServicesSig, Offsets::g_pSoundServicesOff);
	if (soundServices) g_soundServices = Interface::Create(Memory::DerefDeref<void *>(soundServices));
	if (!g_soundServices || !g_soundServices->Hook(SoundHostTime_Hook, SoundHostTime, Offsets::GetHostTime)) return ReportMissing("g_pSoundServices");
}

void TasDeterminism::UnhookStartState() {
	Interface::Delete(g_soundServices);
	g_soundServices = nullptr;
}


// Command numbers. The engine computes a usercmd's random_seed from its number, and CGameMovement::CheckInterval runs the
// stuck, ladder and ground checks on every n-th one. All other movement code gets the real number.

static bool g_newSession;  // the next command is the first of its session
static int g_sessionFirstCmdnum;
static int g_lastCmdnum = -1;
static int g_cmdnumOffset;  // command number - its value in a first playback

static unsigned int MD5PseudoRandom(unsigned int seed) {
	uint8_t digest[16];
	av_md5_sum(digest, (const uint8_t *)&seed, sizeof seed);
	unsigned int result;
	memcpy(&result, digest + 6, sizeof result);
	return result;
}

static void updateCmdnumOffset(int cmdnum) {
	if (g_newSession || cmdnum < g_sessionFirstCmdnum) {
		g_newSession = false;
		g_sessionFirstCmdnum = cmdnum;
		if (Enabled() && InResetSession()) {
			g_cmdnumOffset = cmdnum - g_firstCmdnum;
		} else if (Enabled() && cmdnum <= g_lastCmdnum) {
			g_cmdnumOffset = 0;  // the engine started counting again, as a save load does
		}
	}
	g_lastCmdnum = cmdnum;
}

void TasDeterminism::UsercmdSeed(CUserCmd *cmd) {
	updateCmdnumOffset(cmd->command_number);
	if (PlayingTas()) cmd->random_seed = (int)(MD5PseudoRandom(cmd->command_number - g_cmdnumOffset) & 0x7fffffff);
}

extern Hook g_CheckInterval_Hook;
DECL_DETOUR_T(bool, CheckInterval, int type) {
	auto player = *(char **)((char *)thisptr + Offsets::CGameMovement_player);
	auto cmd = player && PlayingTas() ? *(CUserCmd **)(player + Offsets::CBasePlayer_m_pCurrentCommand) : nullptr;

	if (cmd) cmd->command_number -= g_cmdnumOffset;
	g_CheckInterval_Hook.Disable();
	bool result = CheckInterval(thisptr, type);
	g_CheckInterval_Hook.Enable();
	if (cmd) cmd->command_number += g_cmdnumOffset;
	return result;
}
Hook g_CheckInterval_Hook(CheckInterval_Hook);

ON_INIT {
	if (!Supported()) return;
	CheckInterval = Memory::Scan<decltype(CheckInterval)>(server->Name(), Offsets::CheckInterval);
	if (!CheckInterval) return ReportMissing("CGameMovement::CheckInterval");
	g_CheckInterval_Hook.SetFunc(CheckInterval);
}


// host_remainder, the time that is left over after a frame's last tick. The client interpolates by it. What the frames at
// the menu left in it is replaced with a fraction of a tick that was recorded on a first playback.

static constexpr float TICK_PHASE = 0.125328f;

static float *g_hostRemainder;

static void resetHostRemainder() {
	float ipt = *engine->interval_per_tick;
	int wholeTicks = *g_hostRemainder > 0 ? (int)(*g_hostRemainder / ipt) : 0;
	*g_hostRemainder = ((float)wholeTicks + TICK_PHASE) * ipt;
}

ON_INIT {
	if (!Supported()) return;
	auto code = Memory::Scan(engine->Name(), Offsets::_Host_RunFrame_host_remainderSig);
	if (!code) return ReportMissing("host_remainder");
	g_hostRemainder = Memory::Deref<float *>(code + Offsets::_Host_RunFrame_host_remainderOff);
}


void TasDeterminism::StartStateSessionStart() {
	if (InResetSession()) resetSessionStart();
	if (InStartSequence() && !LoadAfterResetPending()) resetHostRemainder();
	g_newSession = true;
	g_firstConnectPending = false;
}
