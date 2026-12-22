#include "src/GameServer/TgGame/TgMissionObjective/UpdateMatineeNodeStatus/TgMissionObjective__UpdateMatineeNodeStatus.hpp"
#include "src/GameServer/Globals.hpp"
#include "src/GameServer/Stats/MatchStats.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/Utils/Logger/Logger.hpp"
#include <unordered_map>
#include <vector>

// TgSeqEvent_ObjectiveMatineeCommander output-pin indices (from the UC
// defaultproperties): 0=Play, 1=Reverse, 2=Stop, 3=Pause, 4=ChangeDir.
//
// IMPORTANT: pin 3 (Pause) on UE3's SeqAct_Interp is a TOGGLE — each trigger
// flips bPaused. Firing it twice in a row pauses then un-pauses, which is the
// opposite of what we want when consecutive status transitions both map to
// Pause (e.g. attacker-INHOLD 4 → defender-INHOLD 3 during a touch-and-leave).
// We track the last pin fired per actor and suppress consecutive duplicates so
// Pause only toggles on actual state-group changes.
//
// MissionObjectiveStatus → pin mapping. Anything outside the table is a no-op
// (e.g. NONE / ATTACKER_WAITING / ATTACKER_START_NEXT — those don't drive
// the matinee directly).
static int MapStatusToPin(unsigned char eStatus) {
	switch (eStatus) {
		case 6: return 0;  // ATTACKER_INPROGRESS  → Play (payload advances)
		case 5: return 1;  // DEFENDER_INPROGRESS  → Reverse (payload retreats)
		case 1:            // PAUSED
		case 2:            // PAUSED_CONTESTED
		case 3:            // DEFENDER_INHOLD  (hold timer counting down, no movement yet)
		case 4: return 3;  // ATTACKER_INHOLD
		case 7:            // DEFENDER_CAPTURED  (final defender win, payload done)
		case 8: return 2;  // ATTACKER_CAPTURED  (final attacker win, payload reached end)
		default: return -1;
	}
}

// Last pin successfully fired per actor. Single-threaded by assumption
// (UC dispatch is game-thread only, same as the rest of our hooks).
static std::unordered_map<ATgMissionObjective*, int> s_LastFiredPin;

// Escort objectives. Every kismet command to a running matinee also steps it by
// a frame, and same-frame Play + Pause still moves the payload, while the bar
// only advances on the objective's own tick. So kismet only starts and stops the
// matinee; SyncEscortMatinees pauses, resumes and reverses it from the bar.
struct EscortDrive {
	bool  driving = false;
	float lastCaptureTime = 0.0f;
};
static std::unordered_map<ATgMissionObjective*, EscortDrive> s_EscortDrives;
static ATgRepInfo_Game* s_EscortDrivesGRI = nullptr;

// Matinees wired directly to the objective's commander Play / Reverse pins.
static std::vector<USeqAct_Interp*> FindMatinees(ATgMissionObjective* Obj) {
	std::vector<USeqAct_Interp*> found;
	for (int e = 0; e < Obj->GeneratedEvents.Count; e++) {
		USequenceEvent* Evt = Obj->GeneratedEvents.Data[e];
		if (!Evt || !ObjectClassCache::ClassNameContains(Evt, "TgSeqEvent_ObjectiveMatineeCommander")) continue;
		for (int pin = 0; pin <= 1 && pin < Evt->OutputLinks.Count; pin++) {
			FSeqOpOutputLink& Out = Evt->OutputLinks.Data[pin];
			for (int k = 0; k < Out.Links.Count; k++) {
				USequenceOp* Op = Out.Links.Data[k].LinkedOp;
				if (!Op) continue;
				if (!ObjectClassCache::ClassNameContains(Op, "SeqAct_Interp") &&
				    !ObjectClassCache::ClassNameContains(Op, "TgSeqAct_ObjectiveMatinee")) continue;
				USeqAct_Interp* Seq = (USeqAct_Interp*)Op;
				bool known = false;
				for (USeqAct_Interp* s : found) known = known || s == Seq;
				if (!known) found.push_back(Seq);
			}
		}
	}
	return found;
}

static void SetMatineeMotion(ATgMissionObjective* Obj, USeqAct_Interp* Seq, bool paused, bool reverse) {
	// Not started yet, or it reached an end of the track and stopped itself.
	if (!Seq->bIsPlaying) return;

	bool changed = (Seq->bPaused != 0) != paused;
	Seq->bPaused = paused ? 1 : 0;
	if (!paused) {
		changed = changed || (Seq->bReversePlayback != 0) != reverse;
		Seq->bReversePlayback = reverse ? 1 : 0;
		// The rate UC computed for this bar step. UC only pushes it on change,
		// per objective, so a matinee shared by two checkpoints could keep the
		// previous checkpoint's rate.
		const float rate = Obj->s_fPreviousPlayRate;
		if (rate > 0.0f && Seq->PlayRate != rate) {
			Seq->PlayRate = rate;
			changed = true;
		}
	}
	if (!changed) return;

	if (Seq->ReplicatedActor) Seq->ReplicatedActor->eventUpdate();

	if (Logger::IsChannelEnabled("matinee")) {
		const float expected = Obj->m_fTimeToCapture > 0.0f
			? Obj->m_fStartTime + (Obj->m_fStopTime - Obj->m_fStartTime) *
			      (Obj->m_fCurrCaptureTime / Obj->m_fTimeToCapture)
			: 0.0f;
		Logger::Log("matinee",
			"sync prio=%d status=%d %s rate=%.3f bar=%.2f/%.2f track=%.2f expected=%.2f (start=%.2f stop=%.2f)\n",
			Obj->nPriority, (int)Obj->r_eStatus,
			paused ? "PAUSE" : (reverse ? "REVERSE" : "PLAY"), Seq->PlayRate,
			Obj->m_fCurrCaptureTime, Obj->m_fTimeToCapture, Seq->Position, expected,
			Obj->m_fStartTime, Obj->m_fStopTime);
	}
}

void TgMissionObjective__UpdateMatineeNodeStatus::SyncEscortMatinees() {
	if (s_EscortDrives.empty()) return;

	ATgGame* Game = (ATgGame*)Globals::Get().GGameInfo;
	ATgRepInfo_Game* GRI = Game ? (ATgRepInfo_Game*)Game->GameReplicationInfo : nullptr;
	if (!GRI || GRI != s_EscortDrivesGRI) {   // map changed: the keys are stale
		s_EscortDrives.clear();
		return;
	}

	for (int i = 0; i < GRI->m_MissionObjectives.Count; i++) {
		ATgMissionObjective* Obj = GRI->m_MissionObjectives.Data[i];
		if (!Obj) continue;
		auto it = s_EscortDrives.find(Obj);
		if (it == s_EscortDrives.end() || !it->second.driving) continue;

		const float step = Obj->m_fCurrCaptureTime - it->second.lastCaptureTime;
		it->second.lastCaptureTime = Obj->m_fCurrCaptureTime;

		for (USeqAct_Interp* Seq : FindMatinees(Obj)) {
			SetMatineeMotion(Obj, Seq, step == 0.0f, step < 0.0f);
		}
	}
}

// Returns false when the map wires the matinee some other way; the caller then
// falls back to driving it with kismet pins only.
static bool HandleEscortStatus(ATgMissionObjective* Obj, unsigned char eStatus, int pin) {
	if (!ObjectClassCache::ClassNameContains(Obj, "TgMissionObjective_Escort")) return false;

	const std::vector<USeqAct_Interp*> matinees = FindMatinees(Obj);
	if (matinees.empty()) {
		Logger::Log("matinee", "escort objective prio=%d: no matinee on its commander pins, using kismet pins only\n",
			Obj->nPriority);
		return false;
	}

	ATgGame* Game = (ATgGame*)Globals::Get().GGameInfo;
	ATgRepInfo_Game* GRI = Game ? (ATgRepInfo_Game*)Game->GameReplicationInfo : nullptr;
	if (GRI != s_EscortDrivesGRI) {
		s_EscortDrives.clear();
		s_EscortDrivesGRI = GRI;
	}
	EscortDrive& drive = s_EscortDrives[Obj];

	if (pin == 2) {
		drive.driving = false;
		Obj->eventTriggerNodeCommander(2);
	} else if (pin == 0 || pin == 1) {
		// After a Stop the matinee can still read as playing until kismet runs.
		bool start = !drive.driving;
		for (USeqAct_Interp* Seq : matinees) start = start || !Seq->bIsPlaying;
		if (!drive.driving) {
			drive.driving = true;
			drive.lastCaptureTime = Obj->m_fCurrCaptureTime;
		}
		if (start) Obj->eventTriggerNodeCommander(pin);
	}
	// Pause statuses need no command: the bar stops, so the sync pauses it.

	Logger::Log("matinee", "escort prio=%d status=%d pin=%d bar=%.2f track=%.2f playing=%d\n",
		Obj->nPriority, (int)eStatus, pin, Obj->m_fCurrCaptureTime,
		matinees[0]->Position, (int)matinees[0]->bIsPlaying);
	return true;
}

void __fastcall TgMissionObjective__UpdateMatineeNodeStatus::Call(ATgMissionObjective* Obj, void* edx, unsigned char eStatus) {
	if (Obj == nullptr) return;

	// Capture-moment trace for the CTR rotation points (objId 345). Logs EVERY
	// status transition with the live meter + nearby count, so we can see what
	// drives a point to status 7/8 (captured) — players present? meter at an
	// extreme? owner pre-assigned?
	if (Obj->nObjectiveId == 345 && Logger::IsChannelEnabled("ctrrot")) {
		ATgMissionObjective_Proximity* po = (ATgMissionObjective_Proximity*)Obj;
		int nNearby = po->s_CollisionProxy ? po->s_CollisionProxy->m_NearByPlayers.Count : -1;
		Logger::Log("ctrrot",
			"StatusChange %s: -> status=%d ownerTF=%d currOwnerTF=%d defOwnerTF=%d capOnce=%d time=%.2f curr=%.2f nearby=%d active=%d locked=%d\n",
			po->GetName(), (int)eStatus, po->r_nOwnerTaskForce, po->m_nCurrOwnerTaskforce,
			po->nDefaultOwnerTaskForce, (int)po->m_bCaptureOnlyOnce, po->m_fTimeToCapture,
			po->m_fCurrCaptureTime, nNearby, (int)po->r_bIsActive, (int)po->r_bIsLocked);
	}

	// Pass eStatus, not r_eStatus: UC may already have reset the objective.
	MatchStats::OnObjectiveStatus(Obj, (int)eStatus);

	const int pin = MapStatusToPin(eStatus);
	if (pin < 0) return;

	if (HandleEscortStatus(Obj, eStatus, pin)) return;

	// Suppress consecutive duplicate triggers (see the Pause-toggle note above).
	auto it = s_LastFiredPin.find(Obj);
	const bool sameAsLast = (it != s_LastFiredPin.end() && it->second == pin);
	if (sameAsLast) {
		if (Logger::IsChannelEnabled("matinee")) {
			Logger::Log("matinee",
				"TgMissionObjective::UpdateMatineeNodeStatus — %s status=%d → pin=%d  SUPPRESSED (same as last)\n",
				((UObject*)Obj)->GetFullName(), (int)eStatus, pin);
		}
		return;
	}

	if (Logger::IsChannelEnabled("matinee")) {
		// Walk GeneratedEvents and count which TgSeqEvent_ObjectiveMatineeCommander
		// events are bound to this actor — tells us whether the map's Kismet has
		// any commander events wired at all, and helps diagnose "trigger fires
		// but matinee doesn't react" (typically: map didn't wire OutputLinks[pin]
		// to the SeqAct_Interp's matching input).
		int totalEvents = Obj->GeneratedEvents.Count;
		int commanderCount = 0;
		for (int i = 0; i < totalEvents; i++) {
			USequenceEvent* Evt = Obj->GeneratedEvents.Data[i];
			if (Evt == nullptr) continue;
			const char* clsName = Evt->Class ? Evt->Class->GetName() : "?";
			if (strstr(clsName, "TgSeqEvent_ObjectiveMatineeCommander") != nullptr) {
				commanderCount++;
			}
		}
		Logger::Log("matinee",
			"TgMissionObjective::UpdateMatineeNodeStatus — %s status=%d → pin=%d  (GeneratedEvents: %d total, %d MatineeCommander)\n",
			((UObject*)Obj)->GetFullName(), (int)eStatus, pin, totalEvents, commanderCount);
	}

	// eventTriggerNodeCommander wraps TriggerEventClass(TgSeqEvent_ObjectiveMatineeCommander,
	// self, pin) — fires the appropriate output pin on every linked Kismet
	// MatineeCommander event for this actor (Engine populates GeneratedEvents
	// from the map's Kismet at load time).
	Obj->eventTriggerNodeCommander(pin);
	s_LastFiredPin[Obj] = pin;
}
