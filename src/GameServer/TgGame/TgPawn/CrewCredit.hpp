#pragma once

#include "src/pch.hpp"
#include "src/GameServer/Storage/ClientConnectionsData/ClientConnectionsData.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include <unordered_map>

// Credit and death attribution for crewed/hacked bots. Keyed by r_nPawnId.
namespace CrewCredit {

struct Driver {
	int   pawnId = 0;
	float diedAt = -1.0f;
};
inline std::unordered_map<int, Driver> g_driverByBot;

inline bool IsDriven(ATgPawn* P) {
	return P != nullptr && P->r_bIsHacked && P->r_ControlPawn != nullptr;
}

// Player pawn credited for what P does: the driver while driven, else the spawner.
// Driving moves credit only; r_Owner stays with the spawner.
inline ATgPawn* Responsible(ATgPawn* P) {
	if (P == nullptr) return nullptr;
	if (IsDriven(P)) return P->r_ControlPawn;
	if (P->r_Owner != nullptr) return P->r_Owner;
	return P;
}

// P's PlayerController, even while P is crewing (its body is then held by the bot's AI).
inline ATgPlayerController* PlayerControllerOf(ATgPawn* P) {
	if (P == nullptr) return nullptr;
	AController* C = P->Controller;
	if (P->r_bIsHacking && P->s_HackedBot != nullptr && P->s_HackedBot->r_ControlPawn == P)
		C = P->s_HackedBot->Controller;
	if (C == nullptr || !ObjectClassCache::ClassNameContains(C, "PlayerController")) return nullptr;
	return (ATgPlayerController*)C;
}

inline void NoteDriver(ATgPawn* Bot, ATgPawn* DriverPawn) {
	if (Bot == nullptr || DriverPawn == nullptr) return;
	g_driverByBot[Bot->r_nPawnId] = Driver{ (int)DriverPawn->r_nPawnId, -1.0f };
}

inline void NoteDeath(ATgPawn* P) {
	if (P == nullptr || P->WorldInfo == nullptr) return;
	for (auto& kv : g_driverByBot)
		if (kv.second.pawnId == P->r_nPawnId) kv.second.diedAt = P->WorldInfo->TimeSeconds;
}

// The driver that went down with Bot in this same frame, or null. Died() has already
// cleared r_ControlPawn/s_HackedBot by the time kills are attributed.
inline ATgPawn* DriverKilledWith(ATgPawn* Bot) {
	if (Bot == nullptr || Bot->WorldInfo == nullptr) return nullptr;
	auto it = g_driverByBot.find(Bot->r_nPawnId);
	if (it == g_driverByBot.end() || it->second.diedAt != Bot->WorldInfo->TimeSeconds) return nullptr;
	for (const auto& kv : GClientConnectionsData) {
		ATgPawn* P = (ATgPawn*)kv.second.Pawn;
		if (!kv.second.bClosed && P != nullptr && P->r_nPawnId == it->second.pawnId) return P;
	}
	return nullptr;
}

}  // namespace CrewCredit
