#include "src/GameServer/IpDrv/ClientConnection/SendMarshal/ClientConnection__SendMarshal.hpp"

void __fastcall ClientConnection__SendMarshal::Call(UNetConnection* Connection, void* edx, void* Marshal, int bAltQueue) {
	if (!Marshal || !Connection || (uintptr_t)Connection < 0x10000) {
		return;
	}

	void* MarshalVtable = *(void**)Marshal;
	if (!MarshalVtable) {
		return;
	}

	CallOriginal(Connection, edx, Marshal, bAltQueue);
}
