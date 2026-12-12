#pragma once

#include "src/pch.hpp"

// Shared, data-only stealth-visibility predicate.
//
// Two hooks must answer "must this viewer NOT see this stealthed wearer"
// identically: Pawn__IsNetRelevantFor (does the pawn reach the connection at
// all) and ActorChannel__ReplicateActor (the stealth position freeze). If they
// disagree, the pawn is either culled from a viewer whose client would render
// the silhouette, or frozen for a viewer who must not see it.
//
// The viewer's personal scanner is decided from the viewer's OWN replicated
// scanner config, never from ATgPawn::ScannerSeeStealthedPlayer: that native is
// unverified in this binary and the client runs the per-pawn range/FOV/LOS test
// itself in LocalProcessScanner. Keeping the pawn relevant lets that client
// test decide; culling here hands the scanner holder a pawn-less client.
namespace StealthVisibility {

// ASM see-flag bit meaning "can see STEALTHED players". Only
// visibility_config_id 34 carries it (see_flags 0x10), and only the
// stealth-reveal devices use config 34: Visual Scanner 2173/2174/2175/2176 and
// Sensor Boost 2846. The wallhack config (35, see_flags 0x6F) does not, so
// Targeting System / zzVision never count as a stealth reveal.
constexpr int kSeeFlagStealthedPlayers     = 4;
constexpr int kSeeFlagStealthedPlayersMask = 1 << kSeeFlagStealthedPlayers;

// True when Viewer holds an active scanner slot that reveals stealthed players.
bool HoldsStealthScanner(const ATgPawn* Viewer);

}
