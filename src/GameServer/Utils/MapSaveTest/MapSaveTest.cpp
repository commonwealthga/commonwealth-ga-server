#include "src/GameServer/Utils/MapSaveTest/MapSaveTest.hpp"

#include "src/pch.hpp"
#include "src/Config/Config.hpp"
#include "src/GameServer/Globals.hpp"
#include "src/GameServer/Core/FMallocWindows/GAllocator.hpp"
#include "src/GameServer/Core/LoadObject/Core__LoadObject.hpp"
#include "src/GameServer/Utils/ClassPreloader/ClassPreloader.hpp"
#include "src/Utils/Logger/Logger.hpp"

namespace {
	// UObject::LoadPackage(InOuter, Filename, LoadFlags).
	using FnLoadPackage = void*(__cdecl*)(void*, const wchar_t*, unsigned int);
	const FnLoadPackage kLoadPackage = (FnLoadPackage)0x112e53c0;

	// StaticFindObjectFast, same signature as in FireSockets.cpp.
	using FnStaticFindObjectFast = void*(__cdecl*)(void*, void*, int, int, int, int, unsigned int, unsigned int);
	const FnStaticFindObjectFast kStaticFindObjectFast = (FnStaticFindObjectFast)0x112d4e90;

	// Engine FName ctor (hash-correct, wide), same as in FireSockets.cpp.
	using FnEngineFNameCtor = FName*(__thiscall*)(FName*, const wchar_t*, int, int);
	const FnEngineFNameCtor kEngineFNameCtor = (FnEngineFNameCtor)0x112cc8b0;

	// UObject::SavePackage(InOuter, Base, TopLevelFlags (QWORD), Filename, Error,
	// Conform, bForceByteSwapping, bWarnOfLongFilename, SaveFlags).
	using FnSavePackage = int(__cdecl*)(void*, void*, unsigned long long, const wchar_t*,
		void*, void*, int, int, unsigned int);
	const FnSavePackage kSavePackage = (FnSavePackage)0x11367840;

	void** const kGWarn = (void**)0x134237d8;
	UEngine** const kGEngine = (UEngine**)0x119a609c;

	// GPackageFileCache; vtable+0x8 = FindPackageFile.
	void** const kGPackageFileCache = (void**)0x13443f40;

	struct EngineFString {
		wchar_t* Data = nullptr;
		int      Count = 0;
		int      Max = 0;
	};

	bool PackageFileExists(const wchar_t* name) {
		void* cache = *kGPackageFileCache;
		if (!cache) return false;
		using Fn = int(__thiscall*)(void*, const wchar_t*, void*, EngineFString*, int);
		EngineFString out;
		const int ok = (*(Fn**)cache)[2](cache, name, nullptr, &out, 0);
		if (ok) Logger::Log("mapsave", "[mapsave] source file: %ls\n", out.Data ? out.Data : L"?");
		if (out.Data) GAllocator::Free(out.Data);
		return ok != 0;
	}

	// ULevel pre-save uses GEngine->DefaultMaterial for surfaces without a
	// material; a dedicated server never loads it.
	bool EnsureDefaultMaterial() {
		UEngine* engine = *kGEngine;
		if (!engine) return false;
		if (!engine->DefaultMaterial) {
			engine->DefaultMaterial = (UMaterial*)Core__LoadObject::CallOriginal(
				ClassPreloader::GetClass("Class Engine.Material"), nullptr,
				const_cast<wchar_t*>(L"EngineMaterials.DefaultMaterial"), nullptr, 0, nullptr, 0);
		}
		Logger::Log("mapsave", "[mapsave] DefaultMaterial=%p\n", engine->DefaultMaterial);
		return engine->DefaultMaterial != nullptr;
	}

	unsigned int PackageFlags(void* pkg) {
		return *(unsigned int*)((char*)pkg + 0x9C);  // UPackage::PackageFlags (opaque in the SDK)
	}
}

void MapSaveTest::RunIfRequested() {
	const std::string mapName = Config::GetMapSaveTest();
	if (mapName.empty()) return;

	const std::wstring wMap(mapName.begin(), mapName.end());
	Logger::Log("mapsave", "[mapsave] begin map=%s\n", mapName.c_str());

	// LoadPackage asserts on unresolvable names.
	if (!PackageFileExists(wMap.c_str())) {
		Logger::Log("mapsave", "[mapsave] FAILED: package file not found\n");
		return;
	}

	const std::string dir = Config::GetLogDir();
	const std::wstring dst = std::wstring(dir.begin(), dir.end()) + L"\\mapsave_" + wMap + L".ut3";
	if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
		Logger::Log("mapsave", "[mapsave] FAILED: %ls already exists, remove it first\n", dst.c_str());
		return;
	}

	// Linkers created while GIsClient=1 also keep client-only exports.
	int* const isClient = Globals::Get().GIsClient;
	const int savedIsClient = *isClient;
	*isClient = 1;
	// Seek-free loading marks bulk data single-use; textures then free it before the save.
	int* const useSeekFree = Globals::Get().GUseSeekFreeLoading;
	const int savedUseSeekFree = *useSeekFree;
	*useSeekFree = 0;
	const bool haveDefaultMaterial = EnsureDefaultMaterial();
	void* pkg = haveDefaultMaterial ? kLoadPackage(nullptr, wMap.c_str(), 0) : nullptr;
	*isClient = savedIsClient;
	*useSeekFree = savedUseSeekFree;

	if (!haveDefaultMaterial) {
		Logger::Log("mapsave", "[mapsave] FAILED: no default material\n");
		return;
	}

	if (!pkg) {
		Logger::Log("mapsave", "[mapsave] FAILED: LoadPackage returned null\n");
		return;
	}
	Logger::Log("mapsave", "[mapsave] loaded pkg=%p flags=0x%08X\n", pkg, PackageFlags(pkg));

	FName worldName(0);
	kEngineFNameCtor(&worldName, L"TheWorld", 1, 1);
	void* world = kStaticFindObjectFast(nullptr, pkg, worldName.Index, 0, 0, 0, 0, 0);
	if (!world) {
		Logger::Log("mapsave", "[mapsave] FAILED: no TheWorld in package\n");
		return;
	}

	Logger::Log("mapsave", "[mapsave] saving world=%p to %ls\n", world, dst.c_str());
	const int ok = kSavePackage(pkg, world, 0ULL, dst.c_str(), *kGWarn, nullptr, 0, 0, 0);
	Logger::Log("mapsave", "[mapsave] SavePackage returned %d flags=0x%08X\n", ok, PackageFlags(pkg));
}
