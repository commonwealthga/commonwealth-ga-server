#include "src/GameServer/Utils/StealthVisibility/StealthVisibility.hpp"

bool StealthVisibility::HoldsStealthScanner(const ATgPawn* Viewer) {
	if (Viewer == nullptr) return false;
	for (int i = 0; i < 2; ++i) {
		const FScanner_Settings& S = Viewer->r_ScannerSettings[i];
		if (S.EffectGroupId == 0) continue;  // empty slot
		if (S.Scanner_SeeFlag[kSeeFlagStealthedPlayers] != 0) return true;
	}
	return false;
}
