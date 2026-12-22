#include "src/GameServer/TgGame/TgDevice/ServerDetonate/TgDevice__ServerDetonate.hpp"
#include "src/GameServer/Engine/World/GetWorldInfo/World__GetWorldInfo.hpp"
#include "src/GameServer/Globals.hpp"
#include "src/GameServer/TgGame/_deployable_classify/DeployableClassify.hpp"
#include "src/Utils/Logger/Logger.hpp"

#include <vector>

// Matching mirrors the native's own scan: r_Owner == this device AND
// r_nOwnerFireMode == nFireMode.
bool __fastcall TgDevice__ServerDetonate::Call(ATgDevice* Device, void* edx, int nFireMode) {
    if (!Device) return CallOriginal(Device, edx, nFireMode);

    AWorldInfo* worldInfo = World__GetWorldInfo::CallOriginal(
        (UWorld*)Globals::Get().GWorld, nullptr, 0);
    if (!worldInfo || !worldInfo->GRI) return CallOriginal(Device, edx, nFireMode);
    ATgRepInfo_Game* gri = (ATgRepInfo_Game*)worldInfo->GRI;

    // Snapshot first: DestroyIt removes entries from gri->m_Deployables.
    struct Pending { ATgDeployable* dep; unsigned char fireCount; };
    std::vector<Pending> pending;
    for (int i = 0; i < gri->m_Deployables.Count; ++i) {
        ATgDeployable* dep = gri->m_Deployables.Data[i];
        if (!dep) continue;
        if (dep->r_Owner != Device) continue;
        if (dep->r_nOwnerFireMode != nFireMode) continue;
        if (dep->bDeleteMe || dep->m_bInDestroyedState) continue;
        pending.push_back({ dep, dep->r_nFlashFireCount });
    }

    const bool ret = CallOriginal(Device, edx, nFireMode);

    for (const Pending& p : pending) {
        ATgDeployable* dep = p.dep;
        const bool fired = dep->r_nFlashFireCount != p.fireCount;
        Logger::Log("detonate",
            "[ServerDetonate] dep=0x%p id=%d fireMode=%d fired=%d destroyed=%d persist=%.2f LifeSpan=%.2f\n",
            dep, dep->r_nDeployableId, nFireMode, (int)fired,
            (int)dep->m_bInDestroyedState, dep->s_fPersistTime, dep->LifeSpan);

        if (dep->bDeleteMe || dep->m_bInDestroyedState) continue;
        if (dep->s_fPersistTime <= 0.0f) continue;

        // Not fired yet (buildup pending): destroying now would cancel the damage.
        if (!fired) {
            if (dep->LifeSpan <= 0.0f) dep->LifeSpan = dep->s_fPersistTime;
            continue;
        }

        // Spent: destroyed state blocks any further StartFire and plays the death FX.
        DeployableClassify::DispatchDestroyIt(dep, 0 /* bSkipFx */);

        // Keep the actor long enough for r_nReplicateDestroyIt to reach clients.
        if (dep->LifeSpan < dep->s_fPersistTime) dep->LifeSpan = dep->s_fPersistTime;
        dep->bNetDirty       = 1;
        dep->bForceNetUpdate = 1;
    }
    return ret;
}
