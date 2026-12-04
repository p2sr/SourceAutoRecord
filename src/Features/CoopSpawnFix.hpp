#pragma once

#include "Variable.hpp"

struct CUserCmd;

// Makes the co-op partner's respawn and drop the same every time, when both
// players have SAR. The host's server runs the partner's respawn on its own
// clock and their drop one command per tick, while the partner's prediction
// is told which of its commands have run.
namespace CoopSpawnFix {
	// Server: around CPortal_Player::PlayerRunCommand. PreCommand returns
	// false if the command shouldn't run.
	bool PreCommand(void *player);
	void PostCommand(void *player, CUserCmd *cmd);

	// Server: before CBasePlayer::PhysicsSimulate. Returns -1 to hold all of
	// the player's waiting commands, 0 to run them as usual, or a value for
	// gpGlobals->simTicksThisFrame that keeps the newer ones waiting.
	int PreSimulate(void *player);

	// Client: CPrediction::PreEntityPacketReceived's commands_acknowledged,
	// corrected to the commands the server has run.
	void PrePacketEntities(int &commandsAcknowledged);
};  // namespace CoopSpawnFix

extern Variable sar_coop_spawn_fix;
