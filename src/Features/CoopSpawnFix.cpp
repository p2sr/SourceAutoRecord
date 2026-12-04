#include "CoopSpawnFix.hpp"

#include "Entity.hpp"
#include "Event.hpp"
#include "Features/NetMessage.hpp"
#include "Modules/Engine.hpp"
#include "Modules/Server.hpp"
#include "Offsets.hpp"
#include "Utils/SDK.hpp"

#include <cstdint>
#include <cstring>

#define COOP_SPAWN_MESSAGE_TYPE "coop-spawn"

Variable sar_coop_spawn_fix("sar_coop_spawn_fix", "0", "When hosting co-op with a partner who also has SAR, makes the partner respawn and land on the same ticks every time. Above 200 ms ping, briefly pauses as they join so their demo is ready first.\n");

namespace {
	constexpr char LIFE_ALIVE = 0;
	constexpr char LIFE_RESPAWNABLE = 3;
	constexpr int COMMAND_CONTEXT_SIZE = 36;
	constexpr int LEAD = 6;         // ticks before the host the partner respawns
	constexpr int PACE_TICKS = 90;  // ticks from the respawn the partner's commands are paced

	// The respawn. A player's thinks (which respawn them) run inside their
	// own commands at their tick base. The partner's runs 0-8 ticks ahead of
	// the server depending on their connection, so they respawned on a
	// different tick every attempt. While they're dead, their pending think
	// is held back and run on the server's tick plus a fixed lead instead.
	// Until they land, their commands run at consecutive tick bases starting
	// from the respawn's tick plus the lead.
	struct {
		bool partnerReady;  // the partner's SAR follows schedules
		void *player;
		int heldThink;     // tick the held think is due on, or 0
		int dropTickBase;  // tick base of the drop's next command, or 0
		bool simulating;   // inside a simulated GameFrame
		int lastRunCmd;    // the partner's newest command the server ran
	} g_fix;

	// The drop. The server runs a player's commands as they arrive, so how
	// many server ticks the drop took depended on the partner's connection.
	// About 0.1 s before the respawn, the host announces a schedule: the
	// partner's commands from `firstCmd` on run one per server tick, oldest
	// first, starting on `startTick`. Until then they wait (the partner is
	// dead, so nothing is lost), which also buffers them against late
	// packets. A command that arrives late runs as soon as it does, with the
	// next ones, until the drop is back on schedule. The partner's SAR tells
	// its prediction which commands have actually run, so its view doesn't
	// correct itself while commands wait.
	enum class Pace { None, Hold, Run };
	struct {
		Pace phase;
		int firstCmd;
		int startTick;
		int ran;  // paced commands that have run
	} g_pace;

	// The partner's side of the schedule
	struct {
		bool active;
		int firstCmd;
		int startTick;
	} g_follow;

	// The start. The partner's demo starts with a full update, and the server
	// sends them nothing new until they acknowledge it. At high ping that
	// could overlap the drop, so until they first respawn, the host pauses
	// the game while it's waiting (the update itself still arrives).
	constexpr float HOLD_PING = 0.2f;  // the partner's ping the host pauses for
	constexpr int HOLD_TICKS = 600;    // longest it pauses
	struct {
		bool done;
		bool holding;
		int heldTicks;
	} g_start;
}  // namespace

static int &ClientStateInt(int offset) {
	return *reinterpret_cast<int *>(reinterpret_cast<uintptr_t>(engine->cl->ThisPtr()) + offset);
}

// Each message is a kind and up to two numbers
static void SendCoopSpawn(int kind, int a = 0, int b = 0) {
	int msg[3] = {kind, a, b};
	NetMessage::SendMsg(COOP_SPAWN_MESSAGE_TYPE, msg, sizeof msg);
}

static void AbortPace() {
	if (g_pace.phase == Pace::None) return;
	g_pace.phase = Pace::None;
	SendCoopSpawn('A');
}

// How many commands PhysicsSimulate would run, as it collects them from the
// player's command contexts
static int CountWaitingCommands(void *player) {
	auto vector = reinterpret_cast<uintptr_t>(player) + Offsets::m_CommandContext;
	auto contexts = *reinterpret_cast<uint8_t **>(vector);
	int count = *reinterpret_cast<int *>(vector + 12);
	int waiting = 0;
	for (int i = 0; i < count; ++i) {
		auto ctx = contexts + COMMAND_CONTEXT_SIZE * i;
		if (!*reinterpret_cast<int *>(ctx + 12)) continue;
		int numcmds = *reinterpret_cast<int *>(ctx + 20);
		int dropped = *reinterpret_cast<int *>(ctx + 28);
		waiting += numcmds + (dropped < 24 ? dropped : 0);
	}
	return waiting;
}

ON_INIT {
	NetMessage::RegisterHandler(COOP_SPAWN_MESSAGE_TYPE, +[](const void *data, size_t size) {
		int msg[3];
		if (size != sizeof msg) return;
		memcpy(msg, data, sizeof msg);
		switch (msg[0]) {
		case 'R':  // the partner's SAR follows schedules
			if (!engine->IsOrange()) g_fix.partnerReady = true;
			break;
		case 'S':  // a schedule from the host
			if (engine->IsOrange()) g_follow = {true, msg[1], msg[2]};
			break;
		case 'A':  // the host stopped pacing
			if (engine->IsOrange()) g_follow.active = false;
			break;
		}
	});
}

ON_EVENT(SESSION_START) {
	g_follow = {};
	if (engine->IsCoop() && engine->IsOrange() && !engine->IsSplitscreen()) SendCoopSpawn('R');
}

ON_EVENT(SESSION_END) {
	g_fix = {};
	g_pace = {};
	g_follow = {};
	g_start = {};
}

ON_EVENT(PRE_TICK) {
	auto &fix = g_fix;
	auto &pace = g_pace;
	fix.simulating = event.simulating;
	bool enabled = sar_coop_spawn_fix.GetBool() && fix.partnerReady;
	auto player = enabled && engine->IsCoop() && !engine->IsOrange() && !engine->IsSplitscreen() ? server->GetPlayer(2) : nullptr;
	if (player != fix.player) {
		// Back on the partner's own clock
		if (fix.heldThink && fix.player == server->GetPlayer(2)) ((ServerEnt *)fix.player)->field<int>("m_nNextThinkTick") = fix.heldThink;
		AbortPace();
		fix.player = player;
		fix.heldThink = fix.dropTickBase = fix.lastRunCmd = 0;
	}

	auto &start = g_start;
	auto vengine = engine->g_VEngineServer->ThisPtr();
	if (player && player->field<char>("m_lifeState") == LIFE_ALIVE) start.done = true;
	auto net = player && !start.done && start.heldTicks < HOLD_TICKS ? engine->g_VEngineServer->Original<void *(__rescall *)(void *, int)>(Offsets::GetPlayerNetInfo)(vengine, 2) : nullptr;
	// The server is waiting for them to acknowledge a full update
	bool waiting = net && *reinterpret_cast<int *>(Memory::VMT<uintptr_t(__rescall *)(void *)>(net, Offsets::GetMsgHandler)(net) + Offsets::m_nForceWaitForTick) > 0;
	if (start.holding) {
		if (event.simulating) {
			// Someone else unpaused
			start.holding = false;
			start.done = true;
		} else if (waiting) {
			++start.heldTicks;
		} else {
			start.holding = false;
			engine->ServerPause(vengine, false, true);
		}
	} else if (waiting && event.simulating && Memory::VMT<float(__rescall *)(void *, int)>(net, Offsets::GetAvgLatency)(net, 0) > HOLD_PING) {
		start.holding = true;
		engine->ServerPause(vengine, true, true);
	}
	if (!player || !event.simulating) return;

	int tick = server->gpGlobals->tickcount;
	int &nextThink = player->field<int>("m_nNextThinkTick");
	if (player->field<char>("m_lifeState") == LIFE_ALIVE) {
		fix.heldThink = 0;
	} else {
		fix.dropTickBase = 0;
		int due = tick + LEAD;
		if (nextThink > 0) fix.heldThink = nextThink;
		nextThink = -1;
		if (fix.heldThink && fix.heldThink <= due) {
			// As CPlayerMove::RunThink does, on the server's tick plus the lead
			fix.heldThink = 0;
			float curtime = server->gpGlobals->curtime;
			server->gpGlobals->curtime = due * server->gpGlobals->interval_per_tick;
			Memory::VMT<void(__rescall *)(void *)>(player, Offsets::CBaseEntity_Think)(player);
			server->gpGlobals->curtime = curtime;
			if (player->field<char>("m_lifeState") == LIFE_ALIVE) {
				fix.dropTickBase = due;
			} else if (nextThink > 0) {
				fix.heldThink = nextThink;
				nextThink = -1;
			}
		}
	}

	bool alive = player->field<char>("m_lifeState") == LIFE_ALIVE;
	if (pace.phase == Pace::Hold && tick >= pace.startTick) {
		if (alive) {
			pace.phase = Pace::Run;
		} else {
			AbortPace();
		}
	}
	if (pace.phase == Pace::Run && tick >= pace.startTick + PACE_TICKS) pace.phase = Pace::None;

	// The held think will respawn them: announce the drop's schedule. Every
	// command the partner hasn't run yet waits for it.
	if (fix.heldThink && player->field<char>("m_lifeState") == LIFE_RESPAWNABLE && pace.phase == Pace::None) {
		int startTick = fix.heldThink - LEAD;
		if (startTick - tick >= 3 && fix.lastRunCmd > 0) {
			pace = {Pace::Hold, fix.lastRunCmd + 1, startTick, 0};
			SendCoopSpawn('S', pace.firstCmd, pace.startTick);
		}
	}
}

ON_EVENT(POST_TICK) {
	g_fix.simulating = false;
}

int CoopSpawnFix::PreSimulate(void *player) {
	auto &pace = g_pace;
	if (player != g_fix.player || (pace.phase != Pace::Hold && pace.phase != Pace::Run)) return 0;
	if (!g_fix.simulating) {
		// Paused: run commands as usual
		AbortPace();
		return 0;
	}
	int waiting = CountWaitingCommands(player);

	// Run the oldest waiting commands, up to the schedule
	int due = pace.phase == Pace::Hold ? 0 : server->gpGlobals->tickcount - pace.startTick + 1 - pace.ran;
	int run = due < waiting ? due : waiting;
	if (run == waiting) return 0;
	if (run <= 0) return -1;
	return waiting - run + 1;  // PhysicsSimulate keeps simTicksThisFrame - 1 of them
}

bool CoopSpawnFix::PreCommand(void *thisptr) {
	// Commands run while paused still advance the player's clock, and the CM
	// timer with it (the tick that starts the pause still runs)
	if (g_start.holding && !g_fix.simulating) return false;
	auto player = (ServerEnt *)thisptr;
	if (thisptr != g_fix.player || !g_fix.dropTickBase) return true;

	// Paused, the game runs each packet's commands as it arrives, with no
	// time: they'd take ticks of the drop without moving the player
	if (!g_fix.simulating) return false;
	player->field<int>("m_nTickBase") = g_fix.dropTickBase;
	// m_bGamePaused, set by commands that arrived paused, runs this with no time
	player->fieldOff<bool>("m_nTickBase", 4) = false;
	return true;
}

void CoopSpawnFix::PostCommand(void *thisptr, CUserCmd *cmd) {
	if (thisptr != g_fix.player) return;
	auto player = (ServerEnt *)thisptr;
	g_fix.lastRunCmd = cmd->command_number;
	if (g_pace.phase == Pace::Run) ++g_pace.ran;
	if (g_fix.dropTickBase) {
		// The drop's clock carries on from the command that ran, until they land
		g_fix.dropTickBase = player->ground_entity() ? 0 : player->field<int>("m_nTickBase");
	}
}

void CoopSpawnFix::PrePacketEntities(int &commandsAcknowledged) {
	auto &follow = g_follow;
	if (!follow.active || !engine->cl) return;
	int tick = ClientStateInt(Offsets::m_nServerTick);
	if (tick >= follow.startTick + PACE_TICKS) {
		follow.active = false;
		return;
	}

	// The newest command the server has run by this snapshot: one a tick from
	// the start tick, or all it has received if they're late
	int ran = follow.firstCmd - 1 + (tick < follow.startTick ? 0 : tick - follow.startTick + 1);
	int &ack = ClientStateInt(Offsets::command_ack);
	if (ran >= ack) return;
	int last = ClientStateInt(Offsets::last_command_ack);
	if (ran < last) ran = last;
	commandsAcknowledged -= ack - ran;
	ack = ran;
}
