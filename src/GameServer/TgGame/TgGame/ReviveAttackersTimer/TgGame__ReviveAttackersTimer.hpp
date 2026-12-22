#pragma once

#include "src/pch.hpp"
#include "src/Utils/HookBase.hpp"

class TgGame__ReviveAttackersTimer : public HookBase<
	void(__fastcall*)(ATgGame*, void*),
	0x10ad9ca0,
	TgGame__ReviveAttackersTimer> {
public:
	static void __fastcall Call(ATgGame* Game, void* edx);
	static inline void __fastcall CallOriginal(ATgGame* Game, void* edx) {
		m_original(Game, edx);
	};

	// Shared wave logic for both sides; ReviveDefendersTimer calls with bAttackers=false.
	static void RunWave(ATgGame* Game, bool bAttackers);
};

namespace WaveRevives {
	void Reset(ATgGame* game);
	void Tick();
	void Register(ATgGame* game, AController* controller, bool attacker);
	void Cancel(ATgGame* game, AController* controller);
	void Disconnect(int32_t key);
	bool Pending(ATgGame* game, AController* controller);
}

