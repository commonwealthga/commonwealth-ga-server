#include "src/GameServer/TgGame/TgEffect/TrackStats/TgEffect__TrackStats.hpp"
#include "src/GameServer/Combat/SendKillAlert/SendKillAlert.hpp"
#include "src/GameServer/Combat/SendCombatMessage/SendCombatMessage.hpp"
#include "src/GameServer/Combat/MissionAlerts/SendAlert.hpp"
#include "src/GameServer/Globals.hpp"
#include "src/GameServer/Utils/ObjectCache/ObjectCache.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackBotHealing/TgPawn__TrackBotHealing.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackDamagedBot/TgPawn__TrackDamagedBot.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackDamagedPlayer/TgPawn__TrackDamagedPlayer.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackDamageTaken/TgPawn__TrackDamageTaken.hpp"
#include "src/GameServer/TgGame/TgPawn/TickMakeVisibleCalculation/TgPawn__TickMakeVisibleCalculation.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackDefense/TgPawn__TrackDefense.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackHealing/TgPawn__TrackHealing.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackKill/TgPawn__TrackKill.hpp"
#include "src/GameServer/TgGame/TgPawn/TrackKilledBot/TgPawn__TrackKilledBot.hpp"
#include "src/GameServer/TgGame/TgPawn/CrewCredit.hpp"
#include "src/GameServer/TgGame/Morale/MoraleCredit.hpp"
#include "src/GameServer/GameModes/MatchGate.hpp"
#include "src/GameServer/Stats/MatchStats.hpp"
#include "src/GameServer/Stats/DeviceStats.hpp"
#include "src/GameServer/TgGame/_effect_core/BuffWindowTracking.hpp"
#include "src/Utils/Logger/Logger.hpp"
#include <string>

namespace {

// FString lifecycle pattern (used by FireAdd*Alert below): construct fresh
// copies via FString(wchar_t*) → new[] allocates Data, pass-by-memcpy into
// Parms struct (CPF_NeedCtorLink), call ProcessEvent, then null out the
// local FString fields. ProcessEvent's NeedCtorLink cleanup appFree's Data;
// nulling skips the C++ destructor's redundant `delete[]`. Same pattern as
// SpawnPlayerCharacter.cpp:277-285.

// UE3 UFunction flags we toggle to force RPC marshaling.
constexpr uint32_t FUNC_Net         = 0x00000040;
constexpr uint32_t FUNC_NetReliable = 0x00000080;
constexpr uint32_t FUNC_NetClient   = 0x01000000;

// Fire TgPlayerController::AddKillAlert / AddAssistAlert on the target PC,
// forcing it to run as a reliable-client RPC even though UC declares the
// function as a plain `native function` (flags 0x00020400 = Public|Native,
// no Net flags).
//
// Why the dance: these alert natives' bodies build a CMarshal row and call
// PC vtable[0x734] — the local HUD alert dispatcher that renders the same
// toast as AddMoraleReadyAlert. ProcessEvent on a non-Net function runs
// the native body LOCALLY; on the server that's a no-op (no HUD). To get
// the toast on the client, we add FUNC_Net|FUNC_NetClient|FUNC_NetReliable
// to the function's flags just for this call, so the engine's send-side
// RPC machinery picks it up and marshals to the client connection. The
// client receives it, looks up the same UFunction* locally (its flags are
// untouched on that side), and dispatches the native — vtable[0x734]
// fires on the client side and the toast renders.
//
// We restore the original flags after the call so we don't permanently
// mutate the UFunction (unlike the SDK header's buggy `|= ~0x400` which
// ends up setting nearly every flag forever).
void DispatchAsClientRPC(UFunction* pFn, ATgPlayerController* PC,
                         void* parms) {
	if (!pFn || !PC || !parms) return;
	const uint32_t origFlags = pFn->FunctionFlags;
	pFn->FunctionFlags = origFlags | FUNC_Net | FUNC_NetReliable | FUNC_NetClient;
	PC->ProcessEvent(pFn, parms, nullptr);
	pFn->FunctionFlags = origFlags;
}

void FireAddKillAlert(ATgPlayerController* KillerPC, wchar_t* killedSrc,
                      wchar_t* killerSrc, bool killerWasPlayer) {
	if (!KillerPC || !killedSrc) {
		if (Logger::IsChannelEnabled("kills")) {
			Logger::Log("kills", "[FireAddKillAlert] skip — KillerPC=%p killedSrc=%p\n",
				(void*)KillerPC, (void*)killedSrc);
		}
		return;
	}
	static UFunction* pFn = nullptr;
	if (!pFn) {
		pFn = (UFunction*)ObjectCache::Find(
			"Function TgGame.TgPlayerController.AddKillAlert");
	}
	if (!pFn) {
		if (Logger::IsChannelEnabled("kills")) {
			Logger::Log("kills", "[FireAddKillAlert] skip — UFunction not found\n");
		}
		return;
	}

	FString killedNameCopy(killedSrc);
	FString killerNameCopy(killerSrc && killerSrc[0] ? killerSrc : (wchar_t*)L"");

	ATgPlayerController_execAddKillAlert_Parms parms = {};
	memcpy(&parms.KilledName, &killedNameCopy, sizeof(FString));
	memcpy(&parms.KillerName, &killerNameCopy, sizeof(FString));
	parms.KillerWasPlayer = killerWasPlayer ? 1 : 0;

	if (Logger::IsChannelEnabled("kills")) {
		Logger::Log("kills",
			"[FireAddKillAlert] PC=%s killed='%ls' killer='%ls' wasPlayer=%d origFlags=0x%08X PC->Player=%p\n",
			KillerPC->GetName(),
			killedSrc, killerSrc && killerSrc[0] ? killerSrc : L"",
			(int)killerWasPlayer,
			pFn->FunctionFlags,
			(void*)KillerPC->Player);
	}

	DispatchAsClientRPC(pFn, KillerPC, &parms);

	killedNameCopy.Data = nullptr;
	killedNameCopy.Count = killedNameCopy.Max = 0;
	killerNameCopy.Data = nullptr;
	killerNameCopy.Count = killerNameCopy.Max = 0;
}

// Fire `Function TgGame.TgPlayerController.ClientAddKilled` — a real
// reliable-client UC event (FUNC_NetClient set natively) whose UC body
// routes to `TgHUD.AddNewKilledTarget` → `m_PrimaryHUD.m_KillDisplay`
// (the kill-feed widget). Standard RPC marshaling: ProcessEvent on the
// server-side PC and the engine handles client delivery.
void FireClientAddKilled(ATgPlayerController* KillerPC, wchar_t* killedSrc,
                         wchar_t* killerSrc, bool killerWasPlayer) {
	if (!KillerPC || !killedSrc) return;
	static UFunction* pFn = nullptr;
	if (!pFn) {
		pFn = (UFunction*)ObjectCache::Find(
			"Function TgGame.TgPlayerController.ClientAddKilled");
	}
	if (!pFn) return;

	FString killedNameCopy(killedSrc);
	FString killerNameCopy(killerSrc && killerSrc[0] ? killerSrc : (wchar_t*)L"");

	ATgPlayerController_eventClientAddKilled_Parms parms = {};
	memcpy(&parms.KilledName, &killedNameCopy, sizeof(FString));
	memcpy(&parms.KillerName, &killerNameCopy, sizeof(FString));
	parms.KillerWasPlayer = killerWasPlayer ? 1 : 0;

	if (Logger::IsChannelEnabled("kills")) {
		Logger::Log("kills",
			"[FireClientAddKilled] PC=%s killed='%ls' killer='%ls' wasPlayer=%d funcFlags=0x%08X\n",
			KillerPC->GetName(),
			killedSrc, killerSrc && killerSrc[0] ? killerSrc : L"",
			(int)killerWasPlayer,
			pFn->FunctionFlags);
	}

	KillerPC->ProcessEvent(pFn, &parms, nullptr);

	killedNameCopy.Data = nullptr;
	killedNameCopy.Count = killedNameCopy.Max = 0;
	killerNameCopy.Data = nullptr;
	killerNameCopy.Count = killerNameCopy.Max = 0;
}

// Center-screen assist toast, fired ON THE ASSISTER'S PC so they see
// "You assisted <killer> in defeating <victim>."
//
// Delivered via the SAME CHAT_MESSAGE (0x73) piggyback as the working kill
// toast (SendKillAlert), NOT the native AddAssistAlert RPC. The native-RPC
// route (DispatchAsClientRPC, as used by the dead FireAddKillAlert above)
// never lights up the toast — the kill path abandoned it for this reason and
// assists were left behind on it, which is why assist alerts never showed.
//
// MSG_ID 0x653E (asm_data_set_msg_translations):
//   "You assisted @@player_name@@ in defeating @@name@@."
//   @@player_name@@ = killer (PLAYER_NAME slot), @@name@@ = victim (NAME slot).
// Priority APT_Normal (1) + Type ATT_Beneficial (1), 2.0s — matches kill toast.
void SendAssistAlert(ATgPlayerController* AssisterPC, wchar_t* victimSrc,
                     wchar_t* killerSrc) {
	if (!AssisterPC || !victimSrc) return;
	UNetConnection* Conn = (UNetConnection*)AssisterPC->Player;
	if (!Conn || (uintptr_t)Conn < 0x10000) return;

	if (Logger::IsChannelEnabled("kills")) {
		Logger::Log("kills",
			"[SendAssistAlert] PC=%s victim='%ls' killer='%ls' conn=%p\n",
			AssisterPC->GetName(),
			victimSrc, killerSrc && killerSrc[0] ? killerSrc : L"",
			(void*)Conn);
	}

	SendAlert::Send(Conn, /*msgId*/ 0x653E,
	                /*priority=APT_Normal*/  1,
	                /*type=ATT_Beneficial*/  1,
	                /*duration*/             2.0f,
	                /*name=victim*/          victimSrc,
	                /*playerName=killer*/    killerSrc && killerSrc[0] ? killerSrc : nullptr);
}

// Resolve a fire-mode reference to the killer's device id. Mirrors
// `Class'TgGame.TgEffect'.static.GetDeviceIdFromMode` (a stripped native);
// the call chain is fireMode → m_Owner (ATgDevice) → r_nDeviceId. Drives the
// m_KilledByWeapon UILabel on the release dialog.
int ResolveDeviceIdFromFireMode(UObject* deviceModeRef) {
	if (!deviceModeRef) return 0;
	UTgDeviceFire* fireMode = (UTgDeviceFire*)deviceModeRef;
	AActor* owner = fireMode->m_Owner;
	if (!owner) return 0;
	// Class-name substring per reference_sdk_staticclass_misalignment — IsA is
	// unreliable on this server build. Cached lookup, no per-call alloc.
	if (!ObjectClassCache::ClassNameContains(owner, "TgDevice")) return 0;
	return ((ATgDevice*)owner)->r_nDeviceId;
}

// Populate Victim->m_DeathZoomInfo via the UC event SaveDeathInfoForZoomCam.
// The UC body (TgPawn.uc:9345-9382) handles Detonator unwrap and OwnerPRI
// resolution. Early-outs unless Controller is a TgPlayerController, so safe
// to call on any victim — bots no-op.
void FireSaveDeathInfoForZoomCam(ATgPawn* Victim, ATgPawn* KillerForUC,
                                  ATgPawn* KillerOwner, int deviceId, bool bPetKill) {
	if (!Victim || !KillerForUC) return;
	static UFunction* pFnSaveDeath = nullptr;
	if (!pFnSaveDeath) {
		pFnSaveDeath = (UFunction*)ObjectCache::Find(
			"Function TgGame.TgPawn.SaveDeathInfoForZoomCam");
	}
	if (!pFnSaveDeath) return;

	ATgPawn_eventSaveDeathInfoForZoomCam_Parms parms = {};
	parms.KillerOwner = KillerOwner;
	parms.Killer      = KillerForUC;
	parms.DeviceID    = deviceId;
	parms.bPetKill    = bPetKill ? 1 : 0;
	Victim->ProcessEvent(pFnSaveDeath, &parms, nullptr);

	// A driven bot already shows the driver's name; don't also name its spawner.
	if (CrewCredit::IsDriven(KillerForUC) &&
	    Victim->m_DeathZoomInfo.Killer == KillerForUC) Victim->m_DeathZoomInfo.OwnerPRI = nullptr;
}

}  // namespace

// Stats dispatcher only. Morale credit (rate, Output Mod scaling, anti-feedback
// filter, accumulator math, replicated mirror) lives in MoraleCredit::Award —
// invoked at the end of this function. Per the binary's AddMoralePoints native
// decompile + the data audit (2026-05-19), morale gain has no DB-driven rate
// property; constants are calibrated from old-GA playtest evidence and live
// in the MoraleCredit module.
void __fastcall TgEffect__TrackStats::Call(UTgEffect* /*Effect*/, void* /*edx*/,
                                           ATgPawn* Instigator, AActor* Target, FImpactInfoBytes Impact,
                                           float fDamage, int iTargetDeviceModeId,
                                           unsigned long bIsEnemy, float fMissingHealth) {
	if (Instigator == nullptr) return;
	if (Target     == nullptr) return;

	// UC dispatches both damage AND heal through here:
	//   damage path: fDamage = +fHealthChange (post-clamp HP drop)
	//   heal path:   fDamage = -fProratedAmount (negated by caller)
	// Self-effects don't credit (a player healing themselves with their own
	// adrenaline gun, or eating splash from their own grenade). Two shapes:
	//   1. Direct: Instigator == Target.
	//   2. Indirect: Instigator is an owned deployable/pet (turret, medical
	//      station, sensor self-buff, etc.) acting on its deployer — i.e.
	//      Instigator->r_Owner == Target. Without this gate, parking on your
	//      own medical station would farm STYPE_HEALING + morale points.
	const bool selfDirect   = (Target == reinterpret_cast<AActor*>(Instigator));
	const bool selfIndirect = (Instigator->r_Owner != nullptr &&
	    Target == reinterpret_cast<AActor*>(Instigator->r_Owner));
	if (selfDirect || selfIndirect) {
		if (fDamage > 0.0f &&
		    ObjectClassCache::ClassNameContains(Target, "TgPawn")) {
			ATgPawn* victim = (ATgPawn*)Target;

			// Stealth reveal-on-damage still applies to self-inflicted damage
			// (own grenade splash, own mine/turret, fall damage — TakeFallingDamage
			// routes through ApplyDamage(nFallingDamage, self, ...), landing here
			// as selfDirect). Getting hurt should break stealth no matter who or
			// what dealt it; only the STYPE_DAMAGETAKEN/stats credit is excluded
			// for self-damage, not the reveal timer.
			TgPawn__TickMakeVisibleCalculation::QueueRevealPulse(victim->r_nPawnId, 1.0f);

			// Self-kill: without this, m_DeathZoomInfo never gets populated for
			// a self-inflicted death and the release dialog shows "[unknown]".
			// Credit the victim as their own killer (own name + device label).
			if (victim->Health <= 0) {
				const int selfDeviceId = ResolveDeviceIdFromFireMode(
					(UObject*)Impact.dw[0x54 / 4]);
				FireSaveDeathInfoForZoomCam(victim, victim, nullptr,
				                            selfDeviceId, false);
				FireSaveDeathInfoForZoomCam(CrewCredit::DriverKilledWith(victim), Instigator, nullptr,
				                            selfDeviceId, false);
				MatchStats::OnKill(victim, nullptr, victim, selfDeviceId,
				                   /*is_pet_kill=*/false, /*is_self_kill=*/true);
			}
		}
		return;  // self-effects still never credit stats/morale
	}

	// Pre-match gate. Until the match has actually started, damage/heal must
	// not move the scoreboard, device stats, match events or morale — that
	// window is farmable at zero risk. Self-effects above are handled before
	// the gate so their stealth reveal / death-info side effects still run.
	if (!MatchGate::MatchLive(Instigator)) return;

	const bool isHeal = (fDamage < 0.0f);
	const float magnitude = isHeal ? -fDamage : fDamage;
	if (magnitude <= 0.0f) return;

	// ===== Target classification (used by credit decisions below) =====
	// Class-name substring per `feedback_bIsPlayer_unreliable` / `reference_sdk_staticclass_misalignment`.
	// Forcefield first so the "TgDeploy" generic check doesn't shadow it.
	// Single cache lookup, three string::find calls on the cached name.
	const std::string& targetClassName = ObjectClassCache::GetClassName(Target);
	const bool     targetIsForceField = (targetClassName.find("TgDeploy_ForceField") != std::string::npos);
	const bool     targetIsDeployable = (targetClassName.find("TgDeploy")            != std::string::npos);
	const bool     targetIsPawn       = (targetClassName.find("TgPawn")              != std::string::npos);
	ATgPawn*       targetPawn         = targetIsPawn       ? (ATgPawn*)Target       : nullptr;
	ATgDeployable* targetDeployable   = targetIsDeployable ? (ATgDeployable*)Target : nullptr;

	// Ownership: heal/morale credit exclusion for self-stewardship.
	//   Pet pawn: r_Owner points to the deploying pawn.
	//   Deployable: engine field Instigator points to the deploying pawn.
	bool targetIsOwnedByInstigator = false;
	if (targetIsPawn && targetPawn->r_Owner == Instigator) {
		targetIsOwnedByInstigator = true;
	} else if (targetIsDeployable &&
	           (AActor*)targetDeployable->Instigator == (AActor*)Instigator) {
		targetIsOwnedByInstigator = true;
	}

	// "Has client connection" predicate — reused below.
	auto IsRealPlayer = [](AController* ctrl) -> bool {
		if (!ctrl) return false;
		return ObjectClassCache::ClassNameContains(ctrl, "PlayerController");
	};

	// Resolve pet → owner for scoreboard credit (kills/damage/heal credit a
	// player, never a pet bot's own PRI). TrackKill does its own resolution
	// internally; we only need this for the non-TrackKill paths.
	ATgPawn* damageCreditPawn = CrewCredit::Responsible(Instigator);

	// Device that caused this event — same fire-mode reference the kill
	// attribution below uses (FImpactInfo @ 0x54), resolved to an asm device
	// id. Drives the end-of-mission Device Stats tab.
	// skal small optim & clean-up: call ResolveDeviceIdFromFireMode() only once here
	const int killerDeviceId = ResolveDeviceIdFromFireMode((UObject*)Impact.dw[0x54 / 4]);
	int creditDeviceId = killerDeviceId;

	// Deployable-fired (Medical Station heal, mine blast, force wall): the
	// fire mode's m_Owner is the ATgDeployable itself, not an ATgDevice, so
	// the helper above returns 0 and the event would go uncredited. Recover
	// the device the player equipped from the deployable's r_Owner — set on
	// both spawn paths (SpawnDeployable.cpp:1002, TgDeviceFire__Deploy.cpp:160).
	// The DB deployable→device map only covers the case where r_Owner is gone
	// (device destroyed before the blast) and can't disambiguate deployables
	// spawned by more than one device (deployable 81 "Mine" → devices 2225 and
	// 6521), which is why mine kills never reached the tab.
	// Needle is "TgDeploy", not "TgDeployable": subclasses (TgDeploy_ForceField,
	// TgDeploy_Sensor, TgDeploy_Beacon, TgDeploy_Artillery) miss the long one.
	if (creditDeviceId == 0) {
		UTgDeviceFire* fireMode = (UTgDeviceFire*)Impact.dw[0x54 / 4];
		AActor* fmOwner = fireMode ? fireMode->m_Owner : nullptr;
		if (fmOwner != nullptr &&
		    ObjectClassCache::ClassNameContains(fmOwner, "TgDeploy")) {
			ATgDeployable* fmDeployable = (ATgDeployable*)fmOwner;
			if (fmDeployable->r_Owner != nullptr) {
				creditDeviceId = fmDeployable->r_Owner->r_nDeviceId;
			}
			if (creditDeviceId == 0) {
				creditDeviceId = DeviceStats::DeviceIdFromDeployableId(
					fmDeployable->r_nDeployableId);
			}
		}
	}

	// Pet → spawning device, mirroring the pet → owner pawn resolution above.
	// A pet turret shoots with its OWN internal weapon device ("Personal
	// Turret Laser", "Flame Turret Fire"): a data row that never appears in
	// any UI and carries icon_id = 0, so the stats tab would show the GA
	// placeholder icon. Credit the device the player actually equipped
	// ("Personal Turret", "Flame Turret") instead — s_nSpawnerDeviceModeId
	// carries the fire mode that spawned the pet.
	if (Instigator->r_Owner != nullptr && Instigator->s_nSpawnerDeviceModeId > 0) {
		const int spawnerDeviceId =
			DeviceStats::DeviceIdFromModeId(Instigator->s_nSpawnerDeviceModeId);
		if (spawnerDeviceId > 0) creditDeviceId = spawnerDeviceId;
	}

	// ===== Rolling damager history for assist credit =====
	// UC's UpdateDamagers native is stripped (no UC caller). Without
	// rotation, m_SecondToLastDamager stays null forever and TrackKill can
	// only credit healing assists — never damage assists. Shift the
	// history on every damage event so previous damagers are still in the
	// list when the killing blow lands.
	//
	// Resolve to the player (pet → owner, detonator → controller) so the
	// assist credits a real human, not the pet bot.
	if (!isHeal && targetIsPawn && magnitude > 0.0f) {
		ATgPawn* damagerForHistory = Instigator;
		if (ObjectClassCache::ClassNameContains(damagerForHistory, "TgPawn_Detonator") &&
		    damagerForHistory->r_ControlPawn != nullptr) {
			damagerForHistory = damagerForHistory->r_ControlPawn;
		}
		damagerForHistory = CrewCredit::Responsible(damagerForHistory);
		// Self-damage and consecutive same-damager hits don't shift —
		// otherwise a single sustained hose would clobber m_SecondToLastDamager
		// with its own pawn over and over.
		if (damagerForHistory != targetPawn &&
		    damagerForHistory != targetPawn->m_LastDamager) {
			targetPawn->m_SecondToLastDamager = targetPawn->m_LastDamager;
			targetPawn->m_LastDamager        = damagerForHistory;
		}
	}

	// ===== STYPE_DAMAGETAKEN — credit before the team-damage early-return =====
	// User spec: "absorbed = total damage taken post-mitigation / (1+death
	// count)". Total includes team-damage; client derives the absorbed
	// column from STYPE_DAMAGETAKEN. Deployables don't carry their own
	// scoreboard so we only credit pawn victims.
	if (!isHeal && targetIsPawn) {
		TgPawn__TrackDamageTaken::Call(targetPawn, nullptr, (int)magnitude);
	}

	// ===== STYPE_DEFENSE (forcefield branch) — credit before the team-damage early-return =====
	// User spec: defense = damage absorbed by owned forcefield-type
	// deployables. Forcefield takes the hit so its owner gets credit for
	// the damage that didn't reach nearby teammates. Personal-shield branch
	// lives in TgEffectManager::SubmitMitigationDamage (per-shield-tick
	// callback). Enemy damage only — we don't credit team damage to your
	// own forcefield.
	if (!isHeal && bIsEnemy && targetIsForceField && targetDeployable->Instigator) {
		ATgPawn* deployer = (ATgPawn*)targetDeployable->Instigator;
		TgPawn__TrackDefense::Call(deployer, nullptr, 0, (int)magnitude);
	}

	// ===== Kill attribution =====
	//
	// Drives "Killed by X" release-dialog label + "You killed X !" kill-feed
	// toast on the killer's HUD. UC code in TgPawn.Died already sends the
	// chat-line ClientMessage; the on-screen widgets need their own pipes:
	//
	//   - m_DeathZoomInfo: server-side struct on the victim TgPawn, shipped
	//     to the client by the Dying state's `Begin:` latent block calling
	//     DoDeathZoom → ClientDoDeathZoom RPC. UC SaveDeathInfoForZoomCam
	//     (TgPawn.uc:9345) is the populator, originally fired by the
	//     stripped damage-attribution native.
	//   - ClientAddKilled: reliable client RPC on the killer's PC. UC
	//     TgPlayerController.ClientAddKilled forwards to TgHUD.AddNewKilledTarget
	//     → m_PrimaryHUD.m_KillDisplay (the toast widget).
	//
	// TrackStats fires inside the same callstack as the damage event, after
	// Target.TakeDamage has returned (which includes the Died → GotoState
	// state transition). Dying state's `Begin:` latent code runs from the
	// next actor Tick, so we have time to populate m_DeathZoomInfo here
	// before it ships to the client.
	//
	// Only consider damage events targeting a pawn that just dropped to
	// Health <= 0. Heals and damage to deployables don't trigger a kill
	// pipeline; non-fatal damage doesn't fire a death zoom.
	if (!isHeal) {
		if (targetPawn != nullptr && targetPawn->Health <= 0) {
			ATgPawn* Victim = targetPawn;
			// Detonator unwrap: a TgPawn_Detonator (timed bomb, etc.) carries
			// the firing pawn in r_ControlPawn. Mirrors the UC body of
			// SaveDeathInfoForZoomCam.
			ATgPawn* DamagerPawn = Instigator;
			if (ObjectClassCache::ClassNameContains(DamagerPawn, "TgPawn_Detonator") &&
			    DamagerPawn->r_ControlPawn != nullptr) {
				DamagerPawn = DamagerPawn->r_ControlPawn;
			}

			// Pet kill: the actual hit came from a pet bot owned by a player.
			// Both the kill-feed toast and the death-zoom UI need to show
			// "Your <pet> killed X !" — UC differentiates via bPetKill +
			// passing the pet as Killer (with r_Owner resolved internally).
			ATgPawn* KillerOwner = nullptr;
			bool     isPetKill   = false;
			// A driven bot's kill is the driver's own, not a pet kill.
			if (DamagerPawn->r_Owner != nullptr && !CrewCredit::IsDriven(DamagerPawn)) {
				KillerOwner = DamagerPawn->r_Owner;
				isPetKill   = true;
			}

			// m_LastDamager / m_SecondToLastDamager were already updated by
			// the damager-history rotation above (runs on every damage
			// event), so they hold the killing damager + the previous one
			// at this point. No additional write here.

			// The killer's weapon id drives the "Killed by [X] with [Y]"
			// m_KilledByWeapon label on the release dialog. Source it from
			// the fire-mode reference embedded in Impact (FImpactInfo @ 0x54),
			// NOT from iTargetDeviceModeId — that one is the *target's*
			// active fire mode at the time of death (passed to TrackStats
			// for morale-credit gating, not kill attribution).
			// skal moved the call to ResolveDeviceIdFromFireMode() out of the 'if' scope since it was already done earlier, no need to call it twice
			//const int killerDeviceId = ResolveDeviceIdFromFireMode(
			//	(UObject*)Impact.dw[0x54 / 4]);

			// Populate Victim->m_DeathZoomInfo. UC handler no-ops for
			// non-player victims (bots), so call unconditionally.
			FireSaveDeathInfoForZoomCam(Victim, DamagerPawn, KillerOwner,
			                            killerDeviceId, isPetKill);

			// The driver dies with the bot, but only the bot took the hit.
			FireSaveDeathInfoForZoomCam(CrewCredit::DriverKilledWith(Victim), DamagerPawn,
			                            KillerOwner, killerDeviceId, isPetKill);

			if (Logger::IsChannelEnabled("kills")) {
				ATgPawn* logCreditPawn = isPetKill ? KillerOwner : DamagerPawn;
				// GetName/GetFullName share a static buffer — copy each name
				// before format-printing or all %s args alias the last call.
				const char* vRaw = Victim->GetName();
				std::string vName = vRaw ? vRaw : "<null>";
				const char* iRaw = Instigator->GetName();
				std::string iName = iRaw ? iRaw : "<null>";
				const char* dRaw = DamagerPawn->GetName();
				std::string dName = dRaw ? dRaw : "<null>";
				Logger::Log("kills",
					"[TrackStats] kill: victim=%s instigator=%s damager=%s isPet=%d killerDevId=%d "
					"victim.Controller.bIsPlayer=%d creditPawn.Controller.bIsPlayer=%d\n",
					vName.c_str(),
					iName.c_str(),
					dName.c_str(),
					(int)isPetKill,
					killerDeviceId,
					Victim->Controller ? (int)Victim->Controller->bIsPlayer : -1,
					logCreditPawn && logCreditPawn->Controller
						? (int)logCreditPawn->Controller->bIsPlayer : -1);
			}

			// Fire kill-feed notifications on the killer's HUD. Only player
			// killers have a PC to receive these; AI killing a player → no
			// notification (bot has no client connection).
			//
			// Two parallel paths drive two different HUD elements:
			//   1. `ClientAddKilled` reliable-client RPC → kill-feed widget
			//      `m_PrimaryHUD.m_KillDisplay` (corner kill-feed list).
			//   2. `SendKillAlert` → CHAT_MESSAGE marshal carrying
			//      DISPLAY_AS_ALERT — same dispatcher (FUN_10901f00 @
			//      CGameClient+0xf0) the local AddKillAlert uses via
			//      vtable[0x734], just reached over the wire. Drives the
			//      center-screen toast + sound effect.
			ATgPawn* CreditPawn = isPetKill ? KillerOwner : CrewCredit::Responsible(DamagerPawn);
			ATgPlayerController* CreditPC = CrewCredit::PlayerControllerOf(CreditPawn);

			// Null = "You defeated X" instead of "Your <pet> defeated X".
			wchar_t* petName = (isPetKill && DamagerPawn->PlayerReplicationInfo)
				? DamagerPawn->PlayerReplicationInfo->PlayerName.Data
				: nullptr;

			// STYPE_KILLS / STYPE_KILLS_BOT / STYPE_ASSISTS — only enemy
			// kills count toward the scoreboard. TrackKill on the victim
			// handles pet→owner resolution, picks the right kill counter
			// (player vs bot) by victim Controller class, and credits any
			// assisters from m_LastDamager / m_SecondToLastDamager /
			// killer.m_LastHealer with dedup. Calling it here is the only
			// path: TrackKill's native has no UC caller in our build.
			if (bIsEnemy) {
				TgPawn__TrackKill::Call(Victim, nullptr, DamagerPawn);

				// creditDeviceId, not killerDeviceId: same fire mode, but
				// pet→spawning-device resolved (see above).
				DeviceStats::Credit(CreditPawn, creditDeviceId,
				                    IsRealPlayer(Victim->Controller)
				                        ? DeviceStats::kPlayerKills
				                        : DeviceStats::kBotKills,
				                    1);

				// Match event: scoreboard-parity KILL (+assists). Team-kills
				// stay killer-less — the victim's pending DEATH covers them.
				MatchStats::OnKill(CreditPawn, isPetKill ? DamagerPawn : nullptr,
				                   Victim, killerDeviceId, isPetKill,
				                   /*is_self_kill=*/false);
			}

			if (CreditPawn != nullptr && CreditPawn != Victim &&
			    CreditPC != nullptr &&
			    Victim->PlayerReplicationInfo != nullptr) {
				ATgPlayerController* KillerPC = CreditPC;
				wchar_t* killedSrc = Victim->PlayerReplicationInfo->PlayerName.Data;
				wchar_t* killerSrc = petName ? petName : (wchar_t*)L"";

				// Path 1: ClientAddKilled (kill-feed widget).
				FireClientAddKilled(KillerPC, killedSrc, killerSrc, /*killerWasPlayer=*/petName == nullptr);

				// Path 2: Center-screen kill toast via CHAT_MESSAGE piggyback.
				// The client's AddKillAlert (vtable[0x734] @ 0x10964810) builds
				// a CMarshal with DISPLAY_AS_ALERT/ALERT_PRIORITY/etc and routes
				// it through CGameClient+0xf0's chat dispatcher. Our network
				// path (CHAT_MESSAGE opcode 0x73 → FUN_109027e0) lands at the
				// same dispatcher when MSG_ID is present in the marshal. So a
				// server-sent chat marshal with the alert fields lights up the
				// same toast. See SendKillAlert.hpp for the full rationale.
				//
				// For pet kills, pass the pet (DamagerPawn) name so the
				// template "Your <pet> defeated <victim>!" can substitute it
				// into @@player_name@@. Direct kills pass nullptr and the
				// "You defeated <victim>!" template is used instead.
				UNetConnection* KillerConn = (UNetConnection*)KillerPC->Player;
				if (KillerConn && (uintptr_t)KillerConn >= 0x10000) {
					SendKillAlert::Call(KillerConn, killedSrc, petName);
				}

				// Assist alerts — per user spec, ONLY fire on player victims
				// (assist tracking doesn't apply to bot kills). Two
				// independent categories that can stack on the same assister:
				//   - Damage: m_LastDamager / m_SecondToLastDamager on victim
				//     (other players who hit the victim before the killing blow)
				//   - Healing: m_LastHealer on the killer (player who topped
				//     the killer off before they secured the kill)
				// A player who BOTH damaged the victim AND healed the killer
				// gets TWO separate alerts — no dedup between categories,
				// only within damage.
				if (IsRealPlayer(Victim->Controller)) {
					wchar_t* killerNameForAssist = CreditPawn->PlayerReplicationInfo
						? CreditPawn->PlayerReplicationInfo->PlayerName.Data
						: (wchar_t*)L"";

					ATgPawn* damageAssists[2] = {
						Victim->m_LastDamager,
						Victim->m_SecondToLastDamager,
					};
					for (int i = 0; i < 2; i++) {
						ATgPawn* assister = damageAssists[i];
						if (!assister || assister == Victim || assister == CreditPawn) continue;
						// Dedup within damage category only.
						bool dup = false;
						for (int j = 0; j < i; j++) {
							if (damageAssists[j] == assister) { dup = true; break; }
						}
						if (dup) continue;
						ATgPlayerController* AssistPC = CrewCredit::PlayerControllerOf(assister);
						if (!AssistPC) continue;
						SendAssistAlert(AssistPC, killedSrc, killerNameForAssist);
					}

					// Healing assist — independent of damage. m_LastHealer is
					// populated by our heal path below (TrackStats fires for
					// both damage and heal).
					ATgPawn* healer = CreditPawn->m_LastHealer;
					if (healer && healer != Victim && healer != CreditPawn &&
					    IsRealPlayer(healer->Controller)) {
						ATgPlayerController* HealerPC = (ATgPlayerController*)healer->Controller;
						SendAssistAlert(HealerPC, killedSrc, killerNameForAssist);
					}
				}
			}
		}

		// Deployable-destroyed credit. Mirrors the pawn-kill path: enemy
		// deployable down → owner's STYPE_KILLS_BOT++ (per user spec,
		// destroying enemy deployables counts the same as a bot kill). No
		// assists.
		//
		// Edge case (accepted): a DOT can land another tick on the
		// already-destroyed deployable before the engine reaps it. We do
		// not track a "credited" flag — would-be double-credit is rare.
		if (bIsEnemy && targetIsDeployable && targetDeployable->r_nHealth <= 0 &&
		    magnitude > 0.0f) {
			TgPawn__TrackKilledBot::Call(damageCreditPawn, nullptr, 0);
			DeviceStats::Credit(damageCreditPawn, creditDeviceId,
			                    DeviceStats::kBotKills, 1);

			// Match event: DEPLOYABLE_DESTROYED / BEACON_DESTROYED with
			// deployer attribution (design 2026-06-12).
			const bool isBeaconKill =
				targetClassName.find("TgDeploy_Beacon") != std::string::npos;
			MatchStats::OnDeployableDestroyed(damageCreditPawn, targetDeployable,
			                                  isBeaconKill);

			// Beacon destroy carries an additional bonus on top of the
			// bot-kill credit: +3000 STYPE_OBJS for the destroyer and a
			// center-screen "@@player_name@@ destroyed the enemy beacon!"
			// alert broadcast to every player on the destroyer's task
			// force (including the destroyer themselves). Numbers and
			// 5s alert duration per user spec.
			if (isBeaconKill &&
			    damageCreditPawn->PlayerReplicationInfo != nullptr) {
				ATgRepInfo_Player* attackerPRI =
					(ATgRepInfo_Player*)damageCreditPawn->PlayerReplicationInfo;
				attackerPRI->r_Scores[9] += 3000;  // STYPE_OBJS
				attackerPRI->bNetDirty = 1;
				attackerPRI->bForceNetUpdate = 1;

				ATgGame* Game = (ATgGame*)Globals::Get().GGameInfo;
				if (Game != nullptr) {
					Game->eventSendCombatMessage(0x59F4, nullptr, damageCreditPawn, 3000, 0);
				// SendCombatMessage::Call(damageCreditPawn, /*Source=*/nullptr,
				//                         /*Target=*/damageCreditPawn, 3000,
				//                         SendCombatMessage::Type::OBJ_POINTS);
				}

				// Attacker-team alert. Defender-team "your beacon was
				// destroyed!" lives separately on the client side
				// (TgTeamBeaconManager::BeaconDestroyedClient fires when
				// r_BeaconDestroyed replicates) and is not in scope here.
				// MSG_ID 0x653D template: "@@player_name@@ destroyed the
				// enemy beacon!" — fills PLAYER_NAME slot only.
				if (attackerPRI->r_TaskForce != nullptr) {
					SendAlert::BroadcastToTaskforce(
						attackerPRI->r_TaskForce,
						/*msgId*/                0x653D,
						/*priority=APT_High*/    2,
						/*type=ATT_Beneficial*/  1,
						/*duration*/             5.0f,
						/*name*/                 nullptr,
						/*playerName=destroyer*/ attackerPRI->PlayerName.Data);
				}

				if (Logger::IsChannelEnabled("stats")) {
					Logger::Log("stats",
						"[ObjPoints] beacon destroyed by %s (+3000 obj, team alert)\n",
						damageCreditPawn->GetName());
				}
			}
		}
	} else {
		// Heal path — also runs through TrackStats. Populate m_LastHealer on
		// the heal target so future kill events can credit a healing assist.
		// UpdateHealer native is stripped + has no UC callers, so this is
		// the only thing that keeps the field fresh.
		if (targetPawn != nullptr) {
			targetPawn->m_LastHealer = Instigator;
		}

		// STYPE_HEALING credit — credit Instigator (or owner if pet) for
		// heal/repair done to others. Skip self-heal (already filtered at
		// the top) and own pets/deployables (per user spec: repairing your
		// own gear doesn't count). TrackHealing for player heal targets,
		// TrackBotHealing for everything else.
		//
		// Enemy targets skipped entirely — scoreboard AND device columns.
		// Backstab heal riders (flat 50–80 HP skill effects, situational
		// 509) apply WITH THE ENEMY AS TARGET, so without this gate every
		// backstab against a full-HP victim booked the rider as healing/
		// overheal (live: 24k "overheal" on a recon's Dual Daggers, plus
		// STYPE_HEALING credit via TrackBotHealing on enemy bots). Healing
		// an enemy is never healing performance. m_LastHealer above is
		// deliberately left as shipped — changing who earns heal assists
		// is a gameplay decision, not a stats fix.
		if (!targetIsOwnedByInstigator && !bIsEnemy) {
			if (targetIsPawn) {
				const bool victimIsBot = !IsRealPlayer(targetPawn->Controller);
				if (victimIsBot) {
					TgPawn__TrackBotHealing::Call(damageCreditPawn, nullptr,
						0, magnitude, fMissingHealth, 0);
				} else {
					TgPawn__TrackHealing::Call(damageCreditPawn, nullptr,
						0, magnitude, fMissingHealth, 0);
				}
			} else if (targetIsDeployable) {
				TgPawn__TrackBotHealing::Call(damageCreditPawn, nullptr,
					0, magnitude, fMissingHealth, 0);
			}

			// Same overheal exclusion the Track*Healing bodies apply to
			// STYPE_HEALING — only actually-restored HP counts.
			if (targetIsPawn || targetIsDeployable) {
				const float missing = fMissingHealth < 0.0f ? 0.0f : fMissingHealth;
				float effectiveHeal = magnitude;
				if (effectiveHeal > missing) effectiveHeal = missing;
				DeviceStats::Credit(damageCreditPawn, creditDeviceId,
				                    DeviceStats::kHealing, (int)effectiveHeal);

				// The clamped-away remainder is the wasted-heal metric:
				// healing thrown at a target that had no room for it. Same
				// gating as the credit above (self-heal and own-gear repair
				// already filtered), so healing + overheal = total output.
				const int overheal = (int)(magnitude - effectiveHeal);
				if (overheal > 0) {
					MatchStats::OnDeviceOverheal(damageCreditPawn,
					                             creditDeviceId, overheal);
				}
			}
		}
	}
	// ===== end kill attribution =====

	// Damage on a friendly target = team damage. UC also calls TrackTeamDamage
	// in that case (a separate stub) which originally awarded zero morale.
	// Don't credit.
	if (!isHeal && !bIsEnemy) {
		if (Logger::IsChannelEnabled("morale")) {
			Logger::Log("morale",
				"[TrackStats] team-damage no credit: instigator=0x%p target=0x%p fDamage=%.2f\n",
				Instigator, Target, fDamage);
		}
		return;
	}

	// STYPE_DAMAGE credit — only enemy damage counts (team damage already
	// returned above). Covers damage to players, AI bots, and deployables.
	// TrackDamagedPlayer for human-controlled victims, TrackDamagedBot for
	// AI bots and deployables (TrackDamagedBot's body ignores its
	// TargetPawn arg, so passing nullptr for the deployable case is safe).
	if (!isHeal) {
		if (targetIsPawn) {
			const bool victimIsBot = !IsRealPlayer(targetPawn->Controller);
			if (victimIsBot) {
				TgPawn__TrackDamagedBot::Call(damageCreditPawn, nullptr,
					targetPawn, 0, (int)magnitude);
			} else {
				TgPawn__TrackDamagedPlayer::Call(damageCreditPawn, nullptr,
					targetPawn, 0, (int)magnitude);
			}
			DeviceStats::Credit(damageCreditPawn, creditDeviceId,
			                    DeviceStats::kDamage, (int)magnitude);
			// Buff-window benefit: same magnitude, credited to whoever's
			// Frenzy is on the shooter / Protection is on the victim.
			// Separate columns on the buff device's row — no collision with
			// the weapon credit above.
			BuffWindowTracking::OnEnemyPawnDamage(Instigator, targetPawn,
			                                      (int)magnitude);
		} else if (targetIsDeployable) {
			TgPawn__TrackDamagedBot::Call(damageCreditPawn, nullptr,
				nullptr, 0, (int)magnitude);
			DeviceStats::Credit(damageCreditPawn, creditDeviceId,
			                    DeviceStats::kDamage, (int)magnitude);
		}
	}

	// ===== STYPE_OBJS damage-near-owned-point =====
	// Per user spec: 1 dmg = 1 obj pt when EITHER the attacker OR the victim
	// is inside a proximity-objective's collision proxy that is currently
	// owned by the attacker's task force, AND the victim is a human player.
	// Bot/deployable/shield/forcefield victims don't count. Attacker may be
	// anything (turret, pet, player) — credit goes to damageCreditPawn,
	// which is pet→owner resolved.
	//
	// The single TgCollisionProxy per objective is reused as both "on point"
	// and "near point" — there's no separate wider fight-zone array in UC
	// (the engineered "near point" was native-side and stripped). The proxy
	// radius set per-level is generous enough that this is acceptable in
	// practice; if it turns out too restrictive we can layer a distance
	// check on Obj->Location.
	//
	// Break on first match — don't double-credit if both attacker and victim
	// happen to stand inside two different owned proxies simultaneously.
	if (!isHeal && targetIsPawn && IsRealPlayer(targetPawn->Controller) &&
	    magnitude > 0.0f && damageCreditPawn->PlayerReplicationInfo != nullptr) {
		ATgRepInfo_Player* attackerPRI =
			(ATgRepInfo_Player*)damageCreditPawn->PlayerReplicationInfo;
		if (attackerPRI->r_TaskForce != nullptr) {
			const int attackerTeam = (int)attackerPRI->r_TaskForce->r_nTaskForce;

			// Ticket mode (TgGame_Ticket): map-default ownership is bogus —
			// points start "owned" by defender but are functionally neutral
			// until first real capture. Other modes (defense / control etc.):
			// the defender genuinely owns from t=0 and deserves credit for
			// fighting on their initially-owned point. So the
			// `r_bHasBeenCapturedOnce` gate only applies in Ticket mode.
			ATgGame* Game = (ATgGame*)Globals::Get().GGameInfo;
			const bool ticketMode =
				ObjectClassCache::ClassNameContains(Game, "TgGame_Ticket");

			// Scramble: a point is neutral until its capture ends the round, so
			// nobody ever owns the live one. Both teams score for fighting on it.
			const bool rotationMode =
				ObjectClassCache::ClassNameContains(Game, "TgGame_PointRotation");

			// Live list, not ActorCache: that one has no KOTH points and misses
			// objectives spawned after map load.
			ATgRepInfo_Game* GRI = Game
				? (ATgRepInfo_Game*)Game->GameReplicationInfo : nullptr;
			const int objectiveCount = GRI ? GRI->m_MissionObjectives.Count : 0;

			for (int o = 0; o < objectiveCount; o++) {
				ATgMissionObjective* Obj = GRI->m_MissionObjectives.Data[o];
				if (!Obj || !Obj->r_bIsActive) continue;
				if (rotationMode && Obj->r_bIsLocked) continue;
				// Ticket-only: skip pre-capture neutral state. In other modes,
				// trust the map-seeded ownership immediately.
				if (ticketMode && !Obj->r_bHasBeenCapturedOnce) continue;
				// Owned by attacker's team only (r_nOwnerTaskForce is the
				// current owner; flips when captured).
				if (!rotationMode && Obj->r_nOwnerTaskForce != attackerTeam) continue;
				// Must have a collision proxy — covers TgMissionObjective_Proximity
				// and its subclasses (e.g. TgMissionObjective_Escort). Check by
				// class name; the proxy field offset is the same across the
				// Proximity hierarchy but undefined on plain TgMissionObjective.
				const std::string& ocname = ObjectClassCache::GetClassName(Obj->Class);
				if (ocname.find("TgMissionObjective_Proximity") == std::string::npos &&
				    ocname.find("TgMissionObjective_Escort")    == std::string::npos &&
				    ocname.find("TgBaseObjective_KOTH")         == std::string::npos) continue;
				ATgMissionObjective_Proximity* PObj =
					(ATgMissionObjective_Proximity*)Obj;
				if (!PObj->s_CollisionProxy) continue;

				bool inProxy = false;
				for (int i = 0; i < PObj->s_CollisionProxy->m_NearByPlayers.Count; i++) {
					ATgPawn* P = PObj->s_CollisionProxy->m_NearByPlayers.Data[i];
					if (P == damageCreditPawn || P == Instigator || P == targetPawn) {
						inProxy = true;
						break;
					}
				}
				if (!inProxy) continue;

				attackerPRI->r_Scores[9] += (int)magnitude;  // STYPE_OBJS
				attackerPRI->bNetDirty = 1;

				ATgGame* Game = (ATgGame*)Globals::Get().GGameInfo;
				if (Game != nullptr) {
					Game->eventSendCombatMessage(0x59F4, nullptr, damageCreditPawn, (int)magnitude, 0);
				// SendCombatMessage::Call(damageCreditPawn, /*Source=*/nullptr,
				//                         /*Target=*/damageCreditPawn, (int)magnitude,
				//                         SendCombatMessage::Type::OBJ_POINTS);
				}

				if (Logger::IsChannelEnabled("stats")) {
					const char* cRaw = damageCreditPawn->GetName();
					std::string cName = cRaw ? cRaw : "<null>";
					const char* tRaw = targetPawn->GetName();
					std::string tName = tRaw ? tRaw : "<null>";
					Logger::Log("stats",
						"[ObjPoints] dmg-near-pt: %s +%d obj (objId=%d, victim=%s)\n",
						cName.c_str(), (int)magnitude,
						Obj->nObjectiveId, tName.c_str());
				}
				break;
			}
		}
	}

	// Skip morale credit when healing your own pets/deployables. A tech parked
	// on their own Heal Beacon would otherwise rack up infinite morale via
	// repair ticks against their own gear. Self-heal (Target == Instigator) is
	// already filtered at the top of this function.
	if (isHeal && targetIsOwnedByInstigator) return;

	// Morale credit (anti-feedback, recipient gates, Output Mod scaling,
	// accumulator math, replicated mirror) lives in MoraleCredit::Award. The
	// anti-feedback is DB-driven off iTargetDeviceModeId (the source fire mode's
	// id): MoraleCredit's set includes morale devices' own modes AND the
	// explosion modes of the deployables they spawn (Shatter Bomb et al.), so
	// the bomb-chain feedback loop is closed there without any actor-graph walk.

	// skal: handle shatter specifically here when the engine didn't do it properly
	if ((iTargetDeviceModeId==0)&&(creditDeviceId==2113)) iTargetDeviceModeId=2134;

	// A bot is judged by the mode that spawned it, so morale-spawned bots (Personal
	// Vandal) never earn morale, driven or not.
	if (Instigator->s_nSpawnerDeviceModeId > 0) iTargetDeviceModeId = Instigator->s_nSpawnerDeviceModeId;

	MoraleCredit::Award(damageCreditPawn, magnitude, isHeal,
	                    fMissingHealth, iTargetDeviceModeId);
}
