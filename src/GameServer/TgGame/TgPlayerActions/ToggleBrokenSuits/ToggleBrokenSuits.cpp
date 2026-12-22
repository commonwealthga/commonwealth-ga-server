#include "src/GameServer/TgGame/TgPlayerActions/ToggleBrokenSuits/ToggleBrokenSuits.hpp"

#include "src/GameServer/Combat/MissionAlerts/SendAlert.hpp"
#include "src/GameServer/Cosmetics/BrokenSuitSwap.hpp"
#include "src/GameServer/Storage/ClientConnectionsData/ClientConnectionsData.hpp"
#include "src/GameServer/Storage/UserPreferences/UserPreferences.hpp"
#include "src/Utils/Logger/Logger.hpp"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace TgPlayerActions::ToggleBrokenSuitsCmd {

namespace {

struct SessionConnection {
	int32_t connectionId = 0;
	ClientConnectionData* data = nullptr;
};

SessionConnection FindBySessionGuid(const std::string& guid) {
	for (auto& kv : GClientConnectionsData) {
		if (kv.second.SessionGuid == guid) {
			return { kv.first, &kv.second };
		}
	}
	return {};
}

// Last preference pair for which this connection's assembly refresh was forced.
// Only a forced refresh on the live, registered connection whose pending flags
// are already consumed makes an explicit repeat redundant; anything else is
// unknown.
struct AppliedSuitPrefs {
	std::string sessionGuid;
	int64_t userId = 0;
	uint64_t registerGeneration = 0;
	bool showBrokenSuits = false;
	bool showAllSuits = false;
};

std::unordered_map<int32_t, AppliedSuitPrefs> g_appliedSuitPrefs;

void ForgetStaleConnections() {
	for (auto it = g_appliedSuitPrefs.begin(); it != g_appliedSuitPrefs.end();) {
		auto live = GClientConnectionsData.find(it->first);
		if (live == GClientConnectionsData.end() ||
		    live->second.SessionGuid != it->second.sessionGuid ||
		    live->second.PlayerInfo.user_id != it->second.userId ||
		    live->second.PlayerInfo.register_generation != it->second.registerGeneration) {
			it = g_appliedSuitPrefs.erase(it);
		} else {
			++it;
		}
	}
}

struct SuitShowPair {
	bool brokenSuits = true;
	bool allSuits = true;
};

SuitShowPair CachedShowPair(int64_t userId) {
	return {
		UserPreferences::GetBool(userId, BrokenSuitSwap::kPrefKey, BrokenSuitSwap::kPrefDefault),
		UserPreferences::GetBool(userId, BrokenSuitSwap::kPrefKeyAll, BrokenSuitSwap::kPrefAllDefault),
	};
}

void AlertPlayer(ATgPawn_Character* pawn, const char* msg) {
	if (!pawn || !pawn->Controller) return;
	const char* raw = pawn->Controller->Class ? pawn->Controller->Class->GetFullName() : nullptr;
	const std::string ctrlClass(raw ? raw : "");
	if (ctrlClass.find("PlayerController") == std::string::npos) return;

	APlayerController* PC = (APlayerController*)pawn->Controller;
	if (!PC->Player) return;
	UNetConnection* Connection = (UNetConnection*)PC->Player;

	// ASCII zero-extend widen (message text is ASCII-only).
	const std::wstring wmsg(msg, msg + std::strlen(msg));
	SendAlert::SendText(Connection, wmsg.c_str(), 1, 0, 3.0f);
}

// The engine only re-sends r_CustomCharacterAssembly as a delta; after a pref
// flip the viewer's channels still hold the previously-presented values, so
// force every player pawn + PRI into the next net update to re-diff now.
void ForceAssemblyResend() {
	for (auto& kv : GClientConnectionsData) {
		ATgPawn_Character* pawn = kv.second.Pawn;
		if (!pawn) continue;
		pawn->bNetDirty       = 1;
		pawn->bForceNetUpdate = 1;
		auto* PRI = (ATgRepInfo_Player*)pawn->PlayerReplicationInfo;
		if (PRI) {
			PRI->bNetDirty       = 1;
			PRI->bForceNetUpdate = 1;
		}
	}
}

// A forced refresh is only settled once every live target ForceAssemblyResend
// marks has had its pending force/dirty flags consumed by the engine. No live
// target means nothing was refreshed, which stays unknown.
bool RefreshFullyConsumed() {
	bool sawTarget = false;
	for (const auto& kv : GClientConnectionsData) {
		ATgPawn_Character* pawn = kv.second.Pawn;
		if (!pawn || pawn->bDeleteMe) continue;
		sawTarget = true;
		if (pawn->bNetDirty || pawn->bForceNetUpdate) return false;
		APlayerReplicationInfo* pri = pawn->PlayerReplicationInfo;
		if (pri && !pri->bDeleteMe && (pri->bNetDirty || pri->bForceNetUpdate)) return false;
	}
	return sawTarget;
}

} // namespace

void Execute(const std::string& session_guid, int mode, bool all) {
	const char* cmdName = all ? "toggleallsuits" : "togglebrokensuits";
	ForgetStaleConnections();
	const SessionConnection found = FindBySessionGuid(session_guid);
	ClientConnectionData* data = found.data;
	if (!data) {
		Logger::Log("brokensuits",
			"[ChatCmd][DLL] %s guid=%s: no connection; dropping\n",
			cmdName, session_guid.c_str());
		return;
	}
	const int64_t userId = data->PlayerInfo.user_id;
	if (userId <= 0) {
		Logger::Log("brokensuits",
			"[ChatCmd][DLL] %s guid=%s: no user_id; dropping\n",
			cmdName, session_guid.c_str());
		return;
	}

	const char* prefKey    = all ? BrokenSuitSwap::kPrefKeyAll : BrokenSuitSwap::kPrefKey;
	const bool prefDefault = all ? BrokenSuitSwap::kPrefAllDefault : BrokenSuitSwap::kPrefDefault;
	const bool explicitSet = (mode == 0 || mode == 1);

	// The shown value is only known when this exact connection was refreshed
	// for the preference pair still cached for the user, that forced update is
	// no longer pending on any live pawn/PRI, and at least one live target
	// exists. A toggle, a pref changed by another route, a pending refresh, a
	// reconnect or a fresh registration leaves nothing trustworthy here and
	// forces the refresh.
	const SuitShowPair before = CachedShowPair(userId);
	std::optional<bool> previous;
	if (auto it = g_appliedSuitPrefs.find(found.connectionId); it != g_appliedSuitPrefs.end()) {
		const AppliedSuitPrefs& rec = it->second;
		const bool sameConnection =
			rec.registerGeneration != 0 &&
			rec.registerGeneration == data->PlayerInfo.register_generation &&
			rec.userId == userId &&
			rec.sessionGuid == data->SessionGuid;
		const bool samePair =
			rec.showBrokenSuits == before.brokenSuits &&
			rec.showAllSuits == before.allSuits;
		if (sameConnection && samePair && RefreshFullyConsumed()) {
			previous = all ? rec.showAllSuits : rec.showBrokenSuits;
		}
	}

	bool show;
	if (explicitSet) {
		show = (mode == 1);
		UserPreferences::Set(userId, prefKey, show ? "1" : "0");
	} else {
		show = UserPreferences::ToggleBool(userId, prefKey, prefDefault);
	}

	const bool refreshRequired = !explicitSet || !previous || *previous != show;
	if (refreshRequired) {
		ForceAssemblyResend();
		const SuitShowPair after = CachedShowPair(userId);
		AppliedSuitPrefs rec;
		rec.sessionGuid = data->SessionGuid;
		rec.userId = userId;
		rec.registerGeneration = data->PlayerInfo.register_generation;
		rec.showBrokenSuits = after.brokenSuits;
		rec.showAllSuits = after.allSuits;
		g_appliedSuitPrefs[found.connectionId] = std::move(rec);
	}

	Logger::Log("brokensuits",
		"[ChatCmd] %s mode=%d -> show=%d refresh=%d\n",
		cmdName, mode, show ? 1 : 0, refreshRequired ? 1 : 0);

	if (all) {
		AlertPlayer(data->Pawn, show
			? "All suits ENABLED - cosmetics render normally"
			: "All suits DISABLED - other players appear without suits/helmets");
	} else {
		AlertPlayer(data->Pawn, show
			? "Broken suits ENABLED - you see original cosmetics"
			: "Broken suits DISABLED - stutter-prone cosmetics are replaced");
	}
}

} // namespace TgPlayerActions::ToggleBrokenSuitsCmd
