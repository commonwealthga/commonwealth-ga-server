#include "src/GameServer/TgGame/TgGame/ReviveAttackersTimer/TgGame__ReviveAttackersTimer.hpp"
#include "src/GameServer/TgGame/TgGame/CalcAttackerReviveTime/TgGame__CalcAttackerReviveTime.hpp"
#include "src/GameServer/TgGame/TgGame/CalcDefenderReviveTime/TgGame__CalcDefenderReviveTime.hpp"
#include "src/GameServer/Engine/Actor/SetTimer/Actor__SetTimer.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/GameServer/Utils/ObjectCache/ObjectCache.hpp"
#include "src/Utils/Logger/Logger.hpp"
#include "src/GameServer/Globals.hpp"
#include "src/GameServer/Storage/ClientConnectionsData/ClientConnectionsData.hpp"
#include "WaveSchedule.hpp"
#include <chrono>
#include <deque>
#include <string>
#include <unordered_map>

namespace WaveRevives {
namespace {
struct Ticket {
	int controller, controllerClass, pawnId, pawnIndex;
	int32_t connection;
	uint64_t generation, death;
	bool attacker, pending;
};
struct Queue {
	int gameIndex = -1;
	unsigned first = 0;
	std::unordered_map<int, Ticket> registered;
	std::vector<Ticket> sides[2];
	std::deque<Batch<Ticket>> batches;
};
Queue queue;
uint64_t epoch = 0, sequence = 0;

bool Current(ATgGame* game) {
	return game && game == Globals::Get().GGameInfo && game->ObjectInternalInteger == queue.gameIndex;
}

bool Matches(const Ticket& t, AController* c) {
	if (!c || c->bDeleteMe || !c->Pawn || c->Pawn->bDeleteMe || !c->PlayerReplicationInfo ||
		!ObjectClassCache::ClassNameContains(c->Pawn, "TgPawn")) return false;
	auto* pawn = static_cast<ATgPawn*>(c->Pawn);
	auto* tf = static_cast<ATgRepInfo_Player*>(c->PlayerReplicationInfo)->r_TaskForce;
	if (pawn->ObjectInternalInteger != t.pawnIndex || pawn->r_nPawnId != t.pawnId ||
		!tf || tf->bDeleteMe || bool(tf->IsAttacker()) != t.attacker) return false;
	if (!t.connection) return pawn->r_bIsHenchman && ObjectClassCache::ClassNameContains(c, "TgAIController");
	const auto it = GClientConnectionsData.find(t.connection);
	return it != GClientConnectionsData.end() && !it->second.bClosed && !it->second.PlayerInfo.is_spectator &&
		it->second.PlayerInfo.register_generation == t.generation && it->second.Pawn == pawn &&
		ObjectClassCache::ClassNameContains(c, "PlayerController") &&
		(int32_t)static_cast<APlayerController*>(c)->Player == t.connection;
}

void LogReviveState(const char* when, AController* c) {
	if (!Logger::IsChannelEnabled("crew_respawn") || !c->Pawn) return;
	auto* p = static_cast<ATgPawn*>(c->Pawn);
	const std::string pcState(c->GetStateName().GetName());
	const std::string pawnState(p->GetStateName().GetName());
	Logger::Log("crew_respawn",
		"%s pawnId=%d pcState=%s pawnState=%s ctrlOk=%d priOk=%d physics=%d hp=%d crewing=%d hacking=%d hackedBot=%p controlPawn=%p "
		"weapon=%p inHand=%p activeDev=%p desiredInHand=%d posture=%d stun=%d resetChar=%d dying=%d repMove=%d bits3CC=%08x bits3D0=%08x bits3D8=%08x\n",
		when, (int)p->r_nPawnId, pcState.c_str(), pawnState.c_str(), p->Controller == c,
		p->PlayerReplicationInfo == c->PlayerReplicationInfo, (int)p->Physics, p->Health,
		(int)p->r_bIsCrewing, (int)p->r_bIsHacking, (void*)p->s_HackedBot, (void*)p->r_ControlPawn,
		(void*)p->Weapon, (void*)p->m_CurrentInHandDevice, (void*)p->m_ActiveDevice,
		(int)p->r_eDesiredInHand, (int)p->r_ePosture, (int)p->r_eCurrentStunType,
		p->r_nResetCharacter, p->r_nReplicateDying, (int)p->bReplicateMovement,
		*(unsigned*)((char*)p + 0x3CC), *(unsigned*)((char*)p + 0x3D0), *(unsigned*)((char*)p + 0x3D8));
}

void Dispatch(ATgGame* game, Ticket ticket) {
	auto it = queue.registered.find(ticket.controller);
	if (it == queue.registered.end() || it->second.death != ticket.death) return;
	queue.registered.erase(it); // Revive may unregister, re-enter or end the mission.
	// Avoid walking every unrelated mission bot for each revive. Object slots
	// can be recycled, so check the class before reading any controller fields.
	auto* objects = UObject::GObjObjects();
	if (!objects || !objects->Data || ticket.controller < 0 || ticket.controller >= objects->Count) return;
	auto* obj = objects->Data[ticket.controller];
	if (!obj || !obj->Class || obj->Class->ObjectInternalInteger != ticket.controllerClass ||
		obj->ObjectInternalInteger != ticket.controller) return;
	auto* c = static_cast<AController*>(obj);
	if (c->WorldInfo != game->WorldInfo || !Matches(ticket, c) ||
		strcmp(c->GetStateName().GetName(), "Dead") != 0) return;
	// Dead.Revive reuses its pawn (TgPlayerController.uc); no gear or actor creation.
	if (ticket.connection) {
		LogReviveState("before", c);
		static_cast<ATgPlayerController*>(c)->eventRevive();
		LogReviveState("after", c);
	} else if (auto* fn = (UFunction*)ObjectCache::Find("Function TgAIController.Dead.Revive")) {
		ATgAIController_eventRevive_Parms params{};
		c->ProcessEvent(fn, &params, nullptr);
	} else {
		Register(game, c, ticket.attacker);
		auto& list = ticket.attacker ? game->s_AttackerReviveList : game->s_DefenderReviveList;
		list.Add(c);
	}
}
}

void Reset(ATgGame* game) {
	++epoch;
	queue = Queue{};
	if (game) queue.gameIndex = game->ObjectInternalInteger;
}

void Cancel(ATgGame* game, AController* c) {
	if (Current(game) && c) queue.registered.erase(c->ObjectInternalInteger);
}

void Disconnect(int32_t key) {
	for (auto it = queue.registered.begin(); it != queue.registered.end();) {
		if (it->second.connection == key) it = queue.registered.erase(it);
		else ++it;
	}
}

bool Pending(ATgGame* game, AController* c) {
	if (!Current(game) || !c) return false;
	const auto it = queue.registered.find(c->ObjectInternalInteger);
	return it != queue.registered.end() && it->second.pending && Matches(it->second, c);
}

void Register(ATgGame* game, AController* c, bool attacker) {
	if (!game || game->bGameEnded || game->bDeleteMe || game != Globals::Get().GGameInfo ||
		!c || !c->Class || !c->Pawn || !ObjectClassCache::ClassNameContains(c->Pawn, "TgPawn")) return;
	// BeginPlay and InitGameRepInfo may run in either order during travel.
	if (queue.gameIndex == -1 && game->WorldInfo && game->WorldInfo->Game == game) Reset(game);
	if (!Current(game)) return;
	Ticket ticket{c->ObjectInternalInteger, c->Class->ObjectInternalInteger, static_cast<ATgPawn*>(c->Pawn)->r_nPawnId,
		c->Pawn->ObjectInternalInteger, 0, 0, ++sequence, attacker, false};
	if (ObjectClassCache::ClassNameContains(c, "PlayerController")) {
		ticket.connection = (int32_t)static_cast<APlayerController*>(c)->Player;
		const auto it = GClientConnectionsData.find(ticket.connection);
		if (it == GClientConnectionsData.end()) return;
		ticket.generation = it->second.PlayerInfo.register_generation;
	}
	queue.registered[ticket.controller] = ticket;
}

void Collect(ATgGame* game, bool attacker, TArray<AController*>& list) {
	if (!Current(game)) return;
	auto& side = queue.sides[attacker ? 0 : 1];
	side.reserve(side.size() + list.Num());
	for (int i = 0; i < list.Num(); ++i) {
		auto* c = list.Data[i];
		if (!c) continue;
		auto it = queue.registered.find(c->ObjectInternalInteger);
		if (it == queue.registered.end() || it->second.pending || it->second.attacker != attacker) continue;
		if (!Matches(it->second, c) || strcmp(c->GetStateName().GetName(), "Dead") != 0) {
			queue.registered.erase(it);
			continue;
		}
		it->second.pending = true;
		side.push_back(it->second);
	}
	list.Count = 0;
}

void Tick() {
	if (queue.sides[0].empty() && queue.sides[1].empty() && queue.batches.empty()) return;
	auto* objects = UObject::GObjObjects();
	const int index = queue.gameIndex;
	if (!objects || !objects->Data || index < 0 || index >= objects->Count ||
		objects->Data[index] != Globals::Get().GGameInfo) return Reset(nullptr);
	auto* game = static_cast<ATgGame*>(objects->Data[index]);
	if (!game || game->bDeleteMe || game->bGameEnded || !game->WorldInfo || game->WorldInfo->Game != game) return Reset(nullptr);
	using namespace std::chrono;
	const auto now = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
	if (!queue.sides[0].empty() || !queue.sides[1].empty()) {
		queue.batches.emplace_back(now, queue.sides, queue.first);
		queue.first ^= 1;
	}
	const auto world = epoch;
	auto budget = queue.batches.front().Budget();
	while (budget && !queue.batches.empty()) {
		auto& batch = queue.batches.front();
		if (batch.next >= batch.Due(now)) break;
		const Ticket ticket = batch.slots[batch.next++];
		if (batch.next == batch.slots.size()) queue.batches.pop_front();
		--budget;
		Dispatch(game, ticket);
		if (world != epoch || game->bGameEnded || game->bDeleteMe) return;
	}
}
}

// Revives everyone on one side's wave list, then re-arms the wave timer with
// a freshly computed interval (CalcAttacker/DefenderReviveTime).
void TgGame__ReviveAttackersTimer::RunWave(ATgGame* Game, bool bAttackers) {
	TArray<AController*>& List = bAttackers ? Game->s_AttackerReviveList : Game->s_DefenderReviveList;
	const char* side = bAttackers ? "attacker" : "defender";
	if (Game->bGameEnded || Game->bDeleteMe) return;
	if (!Game->s_UseCustomReviveTimer) {
		WaveRevives::Collect(Game, bAttackers, List);
	} else {

	// Snapshot + clear before dispatching: Dead.Revive calls
	// UnRegisterForWaveRevive, which would mutate the list mid-iteration.
	std::vector<AController*> wave;
	for (int i = 0; i < List.Num(); i++) {
		if (List.Data[i] != nullptr) wave.push_back(List.Data[i]);
	}
	List.Count = 0;

	if (!wave.empty()) {
		Logger::Log("revive", "RunWave: reviving %d %ss\n", (int)wave.size(), side);
	}

	for (AController* Controller : wave) {
		if (Controller->bDeleteMe) {
			Logger::Log("revive", "  skipping deleted controller %p\n", Controller);
			continue;
		}
		// Drop anyone no longer in Dead (revived elsewhere, match over, …).
		if (strcmp(Controller->GetStateName().GetName(), "Dead") != 0) {
			if (Logger::IsChannelEnabled("revive")) {
				const std::string ctrlName(Controller->GetName() ? Controller->GetName() : "<null>");
				Logger::Log("revive", "  skipping %s — not in state Dead\n", ctrlName.c_str());
			}
			continue;
		}
		if (Controller->Pawn == nullptr) {
			if (Logger::IsChannelEnabled("revive")) {
				const std::string ctrlName(Controller->GetName() ? Controller->GetName() : "<null>");
				Logger::Log("revive", "  skipping %s — no Pawn\n", ctrlName.c_str());
			}
			continue;
		}

		if (Logger::IsChannelEnabled("revive")) {
			const std::string ctrlName(Controller->GetName() ? Controller->GetName() : "<null>");
			const std::string pawnName(Controller->Pawn->GetName() ? Controller->Pawn->GetName() : "<null>");
			Logger::Log("revive", "  reviving %s %s pawn=%s\n", side, ctrlName.c_str(), pawnName.c_str());
		}

		if (ObjectClassCache::ClassNameContains(Controller, "PlayerController")) {
			((ATgPlayerController*)Controller)->eventRevive();
		} else if (ObjectClassCache::ClassNameContains(Controller, "TgAIController")) {
			// SDK ATgAIController::eventRevive resolves the empty class-level
			// Revive; the real body is the Dead-state override.
			static UFunction* pFnAIRevive = nullptr;
			if (pFnAIRevive == nullptr) {
				pFnAIRevive = (UFunction*)ObjectCache::Find("Function TgAIController.Dead.Revive");
			}
			if (pFnAIRevive != nullptr) {
				ATgAIController_eventRevive_Parms Parms;
				Controller->ProcessEvent(pFnAIRevive, &Parms, nullptr);
			} else {
				Logger::Log("revive", "  ERROR: Function TgAIController.Dead.Revive not found\n");
			}
		} else {
			if (Logger::IsChannelEnabled("revive")) {
				const std::string clsName = ObjectClassCache::GetClassName((UObject*)Controller);
				Logger::Log("revive", "  skipping unsupported controller class %s\n", clsName.c_str());
			}
		}
	}

	// Round starts must complete immediately, without rearming a team timer.
		return;
	}

	float next = bAttackers
		? TgGame__CalcAttackerReviveTime::Call(Game, nullptr)
		: TgGame__CalcDefenderReviveTime::Call(Game, nullptr);
	if (next <= 0.0f) {
		Logger::Log("revive", "RunWave: %s interval <= 0, wave timer not re-armed\n", side);
		return;
	}

	// Keep the replicated interval in sync — repnotify drives the client's
	// looping HUD respawn timer.
	ATgRepInfo_Game* GRI = (ATgRepInfo_Game*)Game->GameReplicationInfo;
	if (GRI != nullptr) {
		if (bAttackers) {
			GRI->r_nSecsToAutoReleaseAttackers = (int)next;
		} else {
			GRI->r_nSecsToAutoReleaseDefenders = (int)next;
		}
	}

	Actor__SetTimer::SetTimer(Game, next, false,
		bAttackers ? FName("ReviveAttackersTimer") : FName("ReviveDefendersTimer"), nullptr);
}

void __fastcall TgGame__ReviveAttackersTimer::Call(ATgGame *Game, void *edx) {
	LogCallBegin();
	RunWave(Game, true);
	LogCallEnd();
}
