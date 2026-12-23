#include "src/GameServer/Utils/MapSaveTest/MapSaveTest.hpp"

#include "src/pch.hpp"
#include "src/Config/Config.hpp"
#include "src/GameServer/Globals.hpp"
#include "src/GameServer/Core/FMallocWindows/GAllocator.hpp"
#include "src/GameServer/Core/LoadObject/Core__LoadObject.hpp"
#include "src/GameServer/Utils/ClassPreloader/ClassPreloader.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/Utils/Logger/Logger.hpp"

#include <fstream>
#include <sstream>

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
	int* const kGForceMinimalShaderCompilation = (int*)0x1343393c;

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

	bool EnsureMaterial(UMaterial*& slot, const wchar_t* name) {
		if (!slot) {
			slot = (UMaterial*)Core__LoadObject::CallOriginal(
				ClassPreloader::GetClass("Class Engine.Material"), nullptr,
				const_cast<wchar_t*>(name), nullptr, 0, nullptr, 0);
		}
		Logger::Log("mapsave", "[mapsave] %ls=%p\n", name, slot);
		return slot != nullptr;
	}

	// A dedicated server never loads these. ULevel pre-save uses DefaultMaterial for
	// surfaces without a material; terrain load uses TerrainErrorMaterial.
	bool EnsureEngineMaterials() {
		UEngine* engine = *kGEngine;
		return engine
			&& EnsureMaterial(engine->DefaultMaterial, L"EngineMaterials.DefaultMaterial")
			&& EnsureMaterial(engine->TerrainErrorMaterial, L"EngineMaterials.MaterialError_Mat");
	}

	struct CodePatch { unsigned char* Addr; unsigned char Old[2]; unsigned char New[2]; };

	// Applies engine code patches for its lifetime; applies none if any site differs.
	class ScopedPatches {
		std::vector<CodePatch> Patches;
		bool Applied = false;

		static void Write(unsigned char* addr, const unsigned char* bytes) {
			DWORD old = 0;
			VirtualProtect(addr, 2, PAGE_EXECUTE_READWRITE, &old);
			memcpy(addr, bytes, 2);
			VirtualProtect(addr, 2, old, &old);
			FlushInstructionCache(GetCurrentProcess(), addr, 2);
		}

	public:
		explicit ScopedPatches(const std::vector<CodePatch>& patches) : Patches(patches) {
			for (const CodePatch& p : Patches) {
				if (memcmp(p.Addr, p.Old, 2) != 0) return;
			}
			for (const CodePatch& p : Patches) Write(p.Addr, p.New);
			Applied = true;
		}
		~ScopedPatches() {
			if (!Applied) return;
			for (const CodePatch& p : Patches) Write(p.Addr, p.Old);
		}
		bool IsApplied() const { return Applied; }
	};

	// Outside the editor, loading a lightmap discards whichever of its directional
	// or simple halves is not in use. These branches skip that.
	const std::vector<CodePatch> kKeepAllLightmaps = {
		{ (unsigned char*)0x111515c7, { 0x74, 0x09 }, { 0x74, 0x29 } },  // FLightMap2D::Serialize
		{ (unsigned char*)0x11152173, { 0x75, 0x34 }, { 0xEB, 0x34 } },  // FLightMap1D::InitResources
		{ (unsigned char*)0x1115219f, { 0x75, 0x08 }, { 0xEB, 0x08 } },
	};

	// FUntypedBulkData::Serialize writes the Saved* fields for data stored in a
	// separate file; only the cooker sets those. Write the loaded fields instead.
	const std::vector<CodePatch> kKeepSeparateBulkData = {
		{ (unsigned char*)0x1134b151, { 0x47, 0x14 }, { 0x47, 0x04 } },  // flags
		{ (unsigned char*)0x1134b15e, { 0x4F, 0x18 }, { 0x4F, 0x08 } },  // element count
		{ (unsigned char*)0x1134b16b, { 0x57, 0x20 }, { 0x57, 0x10 } },  // size on disk
		{ (unsigned char*)0x1134b178, { 0xC7, 0x1C }, { 0xC7, 0x0C } },  // offset in file
	};

	unsigned int PackageFlags(void* pkg) {
		return *(unsigned int*)((char*)pkg + 0x9C);  // UPackage::PackageFlags (opaque in the SDK)
	}

	// UObject::StaticConstructObject, same signature as in FireSockets.cpp.
	using FnStaticConstructObject = void*(__cdecl*)(void*, void*, int, int,
		unsigned int, unsigned int, void*, void*, int, void*);
	const FnStaticConstructObject kStaticConstructObject = (FnStaticConstructObject)0x112e23f0;
	void** const kGError = (void**)0x134237d4;

	// UObject::InitExecution: allocates the state frame and sets RF_HasStack.
	using FnInitExecution = void(__thiscall*)(void*);
	const FnInitExecution kInitExecution = (FnInitExecution)0x112d4050;

	// UObject::Rename(InName, NewOuter, Flags).
	using FnRename = int(__thiscall*)(void*, const wchar_t*, void*, unsigned int);
	const FnRename kRename = (FnRename)0x112e3670;
	constexpr unsigned int kForceNoResetLoaders = 0x1;

	// High dword: RF_Transactional | RF_LoadForClient | RF_LoadForServer | RF_LoadForEdit.
	constexpr unsigned int kMapActorFlagsHigh = 0x00070001;

	// ULevelBase::Actors (opaque in the SDK).
	TArray<AActor*>* LevelActors(ULevel* level) {
		return (TArray<AActor*>*)((char*)level + 0x3C);
	}

	struct RouteKey {
		float   Time;
		FVector Position;
		FVector Euler;  // degrees: roll, pitch, yaw
	};

	struct Placement {
		std::string Kind;  // mesh | start | sun | sky | move | scale | delete | route | from | take | script | replace
		std::string Mesh;  // mesh path, actor name, donor map, or movement track path inside the level
		std::string NewName;  // take, script: name in this map; replace: actor that takes over
		std::vector<RouteKey> Keys;
		bool        WorldFrame = false;  // route: keys are map coordinates
		std::vector<std::pair<int, std::string>> Materials;
		FVector     Location;
		FRotator    Rotation;
		FVector     Scale;
		float       Brightness = 1.0f;
	};

	// Written by tools/udk-maps/convert_map.py and map_changes.py.
	bool ReadPlacements(const std::string& path, std::vector<Placement>& out) {
		std::ifstream in(path.c_str());
		if (!in) {
			Logger::Log("mapsave", "[mapsave] FAILED: cannot open %s\n", path.c_str());
			return false;
		}
		std::string line;
		while (std::getline(in, line)) {
			std::istringstream ls(line);
			Placement p;
			if (!(ls >> p.Kind) || p.Kind[0] == '#') continue;
			p.Location = FVector(0, 0, 0);
			p.Rotation = FRotator(0, 0, 0);
			p.Scale = FVector(1, 1, 1);
			if (p.Kind == "mesh") {
				ls >> p.Mesh >> p.Location.X >> p.Location.Y >> p.Location.Z
					>> p.Rotation.Pitch >> p.Rotation.Yaw >> p.Rotation.Roll
					>> p.Scale.X >> p.Scale.Y >> p.Scale.Z;
			} else if (p.Kind == "mat") {
				int index = -1;
				std::string material;
				ls >> index >> material;
				if (!ls.fail() && index >= 0 && index < 64 && !out.empty() && out.back().Kind == "mesh") {
					out.back().Materials.push_back({ index, material });
					continue;
				}
				ls.setstate(std::ios::failbit);
			} else if (p.Kind == "route") {
				ls >> p.Mesh;
			} else if (p.Kind == "frame") {
				std::string frame;
				ls >> frame;
				if (frame == "world" && !out.empty() && out.back().Kind == "route") {
					out.back().WorldFrame = true;
					continue;
				}
				ls.setstate(std::ios::failbit);
			} else if (p.Kind == "key") {
				RouteKey k;
				ls >> k.Time >> k.Position.X >> k.Position.Y >> k.Position.Z
					>> k.Euler.X >> k.Euler.Y >> k.Euler.Z;
				if (!ls.fail() && !out.empty() && out.back().Kind == "route"
					&& (out.back().Keys.empty() || k.Time > out.back().Keys.back().Time)) {
					out.back().Keys.push_back(k);
					continue;
				}
				ls.setstate(std::ios::failbit);
			} else if (p.Kind == "move") {
				ls >> p.Mesh >> p.Location.X >> p.Location.Y >> p.Location.Z
					>> p.Rotation.Pitch >> p.Rotation.Yaw >> p.Rotation.Roll;
			} else if (p.Kind == "scale") {
				ls >> p.Mesh >> p.Scale.X >> p.Scale.Y >> p.Scale.Z;
			} else if (p.Kind == "delete" || p.Kind == "from") {
				ls >> p.Mesh;
			} else if (p.Kind == "take") {
				ls >> p.Mesh >> p.NewName >> p.Location.X >> p.Location.Y >> p.Location.Z
					>> p.Rotation.Pitch >> p.Rotation.Yaw >> p.Rotation.Roll;
			} else if (p.Kind == "script" || p.Kind == "replace") {
				ls >> p.Mesh >> p.NewName;
			} else if (p.Kind == "start") {
				ls >> p.Location.X >> p.Location.Y >> p.Location.Z
					>> p.Rotation.Pitch >> p.Rotation.Yaw >> p.Rotation.Roll;
			} else if (p.Kind == "sun" || p.Kind == "sky") {
				ls >> p.Location.X >> p.Location.Y >> p.Location.Z
					>> p.Rotation.Pitch >> p.Rotation.Yaw >> p.Rotation.Roll >> p.Brightness;
			} else {
				ls.setstate(std::ios::failbit);
			}
			if (ls.fail()) {
				Logger::Log("mapsave", "[mapsave] FAILED: bad placement line: %s\n", line.c_str());
				return false;
			}
			out.push_back(p);
		}
		return !out.empty();
	}

	// The level pre-save reads these for texture streaming (position and scale
	// only); they are normally computed on attach, and this level is never attached.
	void SetSavedTransform(UStaticMeshComponent* comp, const Placement& p) {
		FMatrix& m = comp->LocalToWorld;
		memset(&m, 0, sizeof(m));
		m.XPlane.X = p.Scale.X;
		m.YPlane.Y = p.Scale.Y;
		m.ZPlane.Z = p.Scale.Z;
		m.WPlane.X = p.Location.X; m.WPlane.Y = p.Location.Y; m.WPlane.Z = p.Location.Z;
		m.WPlane.W = 1.0f;
		memset(&comp->Bounds, 0, sizeof(comp->Bounds));
		comp->Bounds.Origin = p.Location;
	}

	AActor* ConstructActor(ULevel* level, const char* className, const Placement& p) {
		UClass* cls = ClassPreloader::GetClass(className);
		AActor* actor = cls ? (AActor*)kStaticConstructObject(
			cls, level, 0, 0, 0, kMapActorFlagsHigh, nullptr, *kGError, 0, nullptr) : nullptr;
		if (!actor) {
			Logger::Log("mapsave", "[mapsave] FAILED: could not construct %s\n", className);
			return nullptr;
		}
		actor->Location = p.Location;
		actor->Rotation = p.Rotation;
		actor->Tag = cls->Name;
		return actor;
	}

	// Outer == actor proves the component is an instance, not the shared class template.
	bool IsInstanced(UActorComponent* comp, AActor* actor) {
		if (comp && comp->Outer == actor) return true;
		Logger::Log("mapsave", "[mapsave] FAILED: component was not instanced\n");
		return false;
	}

	bool AddLight(ULevel* level, const Placement& p) {
		ALight* light = (ALight*)ConstructActor(level,
			p.Kind == "sun" ? "Class Engine.DirectionalLight" : "Class Engine.SkyLight", p);
		if (!light || !IsInstanced(light->LightComponent, light)) return false;
		// No baked lighting exists for added meshes, so light them at runtime.
		light->LightComponent->bForceDynamicLight = 1;
		light->LightComponent->CastShadows = 0;
		light->LightComponent->Brightness = p.Brightness;
		kInitExecution(light);
		LevelActors(level)->Add(light);
		return true;
	}

	bool MovePlayerStarts(ULevel* level, const Placement& p) {
		int moved = 0;
		TArray<AActor*>* actors = LevelActors(level);
		for (int i = 0; i < actors->Count; i++) {
			AActor* a = actors->Data[i];
			if (!a || !ObjectClassCache::ClassNameContains(a, "PlayerStart")) continue;
			a->Location = p.Location;
			a->Rotation = p.Rotation;
			moved++;
		}
		Logger::Log("mapsave", "[mapsave] moved %d PlayerStart(s)\n", moved);
		return moved > 0;
	}

	bool AddStaticMeshActor(ULevel* level, UStaticMesh* mesh,
		std::map<std::string, UMaterialInterface*>& materials, const Placement& p) {
		AStaticMeshActor* actor = (AStaticMeshActor*)ConstructActor(level, "Class Engine.StaticMeshActor", p);
		if (!actor || !IsInstanced(actor->StaticMeshComponent, actor)) return false;
		actor->StaticMeshComponent->StaticMesh = mesh;
		for (const auto& m : p.Materials) {
			TArray<UMaterialInterface*>& slots = actor->StaticMeshComponent->Materials;
			while (slots.Count <= m.first) slots.Add(nullptr);
			slots.Data[m.first] = materials[m.second];
		}
		SetSavedTransform(actor->StaticMeshComponent, p);
		actor->DrawScale3D = p.Scale;
		kInitExecution(actor);
		LevelActors(level)->Add(actor);
		return true;
	}

	// Object at a dotted path below outer; null if any part is missing.
	void* FindInside(void* outer, const std::string& path) {
		void* object = outer;
		std::istringstream parts(path);
		std::string part;
		while (object && std::getline(parts, part, '.')) {
			const std::wstring wPart(part.begin(), part.end());
			FName name(0);
			kEngineFNameCtor(&name, wPart.c_str(), 1, 1);
			int number = 0;
			memcpy(&number, name.unknownData00, sizeof(number));
			object = kStaticFindObjectFast(nullptr, object, name.Index, number, 0, 0, 0, 0);
		}
		return object;
	}

	ULevel* FindLevel(void* world) {
		// Looked up by name: the SDK's UWorld::PersistentLevel reads null here.
		FName levelName(0);
		kEngineFNameCtor(&levelName, L"PersistentLevel", 1, 1);
		ULevel* level = (ULevel*)kStaticFindObjectFast(nullptr, world, levelName.Index, 0, 0, 0, 0, 0);
		if (!level) {
			Logger::Log("mapsave", "[mapsave] FAILED: no PersistentLevel in world\n");
			return nullptr;
		}

		// Actors[0] is the level's WorldInfo; anything else means a wrong offset.
		const TArray<AActor*>* actors = LevelActors(level);
		Logger::Log("mapsave", "[mapsave] level=%p actors data=%p count=%d max=%d\n",
			level, actors->Data, actors->Count, actors->Max);
		if (!actors->Data || actors->Count <= 0 || actors->Count > actors->Max
			|| !actors->Data[0] || actors->Data[0]->Outer != level) {
			Logger::Log("mapsave", "[mapsave] FAILED: level actor list looks wrong\n");
			return nullptr;
		}
		return level;
	}

	// Pre-save can fire script events, which read WorldInfo->NetMode. It is
	// transient and only set when a level is started.
	void SetWorldInfo(ULevel* level) {
		TArray<AActor*>* actors = LevelActors(level);
		AWorldInfo* info = (AWorldInfo*)actors->Data[0];
		for (int i = 0; i < actors->Count; i++) {
			if (actors->Data[i]) actors->Data[i]->WorldInfo = info;
		}
	}

	// Applies move | scale | delete to an actor that is already in the map.
	bool EditActor(ULevel* level, const Placement& p) {
		const std::wstring wName(p.Mesh.begin(), p.Mesh.end());
		FName name(0);
		kEngineFNameCtor(&name, wName.c_str(), 1, 1);
		TArray<AActor*>* actors = LevelActors(level);
		for (int i = 1; i < actors->Count; i++) {
			AActor* a = actors->Data[i];
			// Whole FName: "Foo_1" and "Foo_2" share an index and differ in the number.
			if (!a || memcmp(&a->Name, &name, sizeof(FName)) != 0) continue;
			if (p.Kind == "move") {
				a->Location = p.Location;
				a->Rotation = p.Rotation;
			} else if (p.Kind == "scale") {
				a->DrawScale = 1.0f;
				a->DrawScale3D = p.Scale;
			} else {
				actors->Data[i] = nullptr;  // empty slots are normal in a level
				// A path node standing on it would keep it in the saved file.
				for (int j = 0; j < actors->Count; j++) {
					if (actors->Data[j] && actors->Data[j]->Base == a) actors->Data[j]->Base = nullptr;
				}
			}
			return true;
		}
		Logger::Log("mapsave", "[mapsave] FAILED: no actor named %s\n", p.Mesh.c_str());
		return false;
	}

	void SetCurve(FInterpCurveVector& curve, const std::vector<RouteKey>& keys, FVector RouteKey::* value) {
		const unsigned char mode = curve.Points.Data[0].InterpMode;
		curve.Points.Clear();
		for (size_t i = 0; i < keys.size(); i++) {
			FInterpCurvePointVector point;
			memset(&point, 0, sizeof(point));
			point.InVal = keys[i].Time;
			point.OutVal = keys[i].*value;
			point.InterpMode = mode;
			if (i > 0 && i + 1 < keys.size()) {  // same as the engine's automatic tangents
				const FVector& a = keys[i - 1].*value;
				const FVector& b = keys[i + 1].*value;
				const float dt = keys[i + 1].Time - keys[i - 1].Time;
				point.ArriveTangent = FVector((b.X - a.X) / dt, (b.Y - a.Y) / dt, (b.Z - a.Z) / dt);
				point.LeaveTangent = point.ArriveTangent;
			}
			curve.Points.Add(point);
		}
	}

	// Replaces the keys of the Matinee movement track that carries the payload.
	bool SetRoute(ULevel* level, const Placement& p) {
		UInterpTrackMove* track = (UInterpTrackMove*)FindInside(level, p.Mesh);
		if (!track || track == (void*)level) {
			Logger::Log("mapsave", "[mapsave] FAILED: %s not found\n", p.Mesh.c_str());
			return false;
		}
		const std::string className = ObjectClassCache::GetClassName(track);
		const int pos = track->PosTrack.Points.Count;
		const int euler = track->EulerTrack.Points.Count;
		const int look = track->LookupTrack.Points.Count;
		if (className != "Class Engine.InterpTrackMove" || p.Keys.size() < 2 || pos < 2 || euler != pos || look != pos) {
			Logger::Log("mapsave", "[mapsave] FAILED: %s is %s with keys pos=%d euler=%d lookup=%d new=%d\n",
				p.Mesh.c_str(), className.c_str(), pos, euler, look, (int)p.Keys.size());
			return false;
		}
		const int before = track->PosTrack.Points.Count;
		// A relative track is re-anchored to the payload's current rotation on every restart.
		if (p.WorldFrame) track->MoveFrame = 0;  // IMF_World
		SetCurve(track->PosTrack, p.Keys, &RouteKey::Position);
		SetCurve(track->EulerTrack, p.Keys, &RouteKey::Euler);
		FInterpLookupPoint lookup = track->LookupTrack.Points.Data[0];
		track->LookupTrack.Points.Clear();
		for (const RouteKey& k : p.Keys) {
			lookup.Time = k.Time;
			track->LookupTrack.Points.Add(lookup);
		}
		Logger::Log("mapsave", "[mapsave] route keys %d -> %d\n", before, track->PosTrack.Points.Count);
		return true;
	}

	// Moves an actor (take) or a top-level script object (script) out of the donor
	// map's level. Links between moved objects stay intact.
	bool TakeFromDonor(ULevel* level, ULevel* donor, const Placement& p) {
		const bool isActor = p.Kind == "take";
		const std::string parent = isActor ? "" : "Main_Sequence.";
		UObject* object = donor ? (UObject*)FindInside(donor, parent + p.Mesh) : nullptr;
		USequence* sequence = (USequence*)FindInside(level, "Main_Sequence");
		if (!object || !sequence || FindInside(level, parent + p.NewName)) {
			Logger::Log("mapsave", "[mapsave] FAILED: cannot take %s as %s (donor=%p object=%p sequence=%p)\n",
				p.Mesh.c_str(), p.NewName.c_str(), donor, object, sequence);
			return false;
		}
		const std::wstring wName(p.NewName.begin(), p.NewName.end());
		kRename(object, wName.c_str(), isActor ? (void*)level : (void*)sequence, kForceNoResetLoaders);
		if (isActor) {
			AActor* actor = (AActor*)object;
			actor->Location = p.Location;
			actor->Rotation = p.Rotation;
			LevelActors(level)->Add(actor);
			TArray<AActor*>* old = LevelActors(donor);
			for (int i = 0; i < old->Count; i++) {
				if (old->Data[i] == actor) old->Data[i] = nullptr;
			}
		} else {
			((USequenceObject*)object)->ParentSequence = sequence;
			sequence->SequenceObjects.Add((USequenceObject*)object);
		}
		Logger::Log("mapsave", "[mapsave] took %s as %s\n", p.Mesh.c_str(), p.NewName.c_str());
		return true;
	}

	// Deletes an actor and points the level script's events at another one.
	bool ReplaceActor(ULevel* level, const Placement& p) {
		AActor* from = (AActor*)FindInside(level, p.Mesh);
		AActor* to = (AActor*)FindInside(level, p.NewName);
		USequence* sequence = (USequence*)FindInside(level, "Main_Sequence");
		if (!from || !to || !sequence) {
			Logger::Log("mapsave", "[mapsave] FAILED: cannot replace %s=%p with %s=%p\n",
				p.Mesh.c_str(), from, p.NewName.c_str(), to);
			return false;
		}
		int events = 0;
		for (int i = 0; i < sequence->SequenceObjects.Count; i++) {
			USequenceObject* object = sequence->SequenceObjects.Data[i];
			if (!object || !ObjectClassCache::ClassNameContains(object, "SeqEvent")) continue;
			USequenceEvent* event = (USequenceEvent*)object;
			if (event->Originator != from) continue;
			event->Originator = to;
			events++;
		}
		Logger::Log("mapsave", "[mapsave] %s takes over %d event(s) from %s\n",
			p.NewName.c_str(), events, p.Mesh.c_str());
		Placement gone = p;
		gone.Kind = "delete";
		return EditActor(level, gone);
	}

	bool ApplyPlacements(ULevel* level, ULevel* donor, const std::vector<Placement>& placements,
		std::map<std::string, UStaticMesh*>& meshes, std::map<std::string, UMaterialInterface*>& materials) {
		const int before = LevelActors(level)->Count;
		for (const Placement& p : placements) {
			if (p.Kind == "from") continue;
			const bool ok = p.Kind == "take" || p.Kind == "script" ? TakeFromDonor(level, donor, p)
				: p.Kind == "replace" ? ReplaceActor(level, p)
				: p.Kind == "mesh" ? AddStaticMeshActor(level, meshes[p.Mesh], materials, p)
				: p.Kind == "move" || p.Kind == "scale" || p.Kind == "delete" ? EditActor(level, p)
				: p.Kind == "route" ? SetRoute(level, p)
				: p.Kind == "start" ? MovePlayerStarts(level, p)
				: AddLight(level, p);
			if (!ok) return false;
		}
		Logger::Log("mapsave", "[mapsave] level actors %d -> %d\n", before, LevelActors(level)->Count);
		return true;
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
	const std::string placeFile = Config::GetMapPlaceFile();
	std::vector<Placement> placements;
	if (!placeFile.empty() && !ReadPlacements(placeFile, placements)) {
		Logger::Log("mapsave", "[mapsave] FAILED: no usable placements in %s\n", placeFile.c_str());
		return;
	}
	const std::wstring dst = std::wstring(dir.begin(), dir.end()) + L"\\mapsave_" + wMap
		+ (placements.empty() ? L"" : L"_placed") + L".ut3";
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
	const bool haveMaterials = EnsureEngineMaterials();
	void* pkg = nullptr;
	if (haveMaterials) {
		ScopedPatches keep(kKeepAllLightmaps);
		Logger::Log("mapsave", "[mapsave] keep all lightmaps=%d\n", keep.IsApplied() ? 1 : 0);
		pkg = kLoadPackage(nullptr, wMap.c_str(), 0);
	}
	std::map<std::string, UStaticMesh*> meshes;
	std::map<std::string, UMaterialInterface*> materials;
	void* donorPkg = nullptr;
	if (pkg) {
		for (const Placement& p : placements) {
			if (p.Kind == "from" && !donorPkg) {
				const std::wstring wDonor(p.Mesh.begin(), p.Mesh.end());
				if (PackageFileExists(wDonor.c_str())) donorPkg = kLoadPackage(nullptr, wDonor.c_str(), 0);
				Logger::Log("mapsave", "[mapsave] donor %s = %p\n", p.Mesh.c_str(), donorPkg);
			}
			for (const auto& m : p.Materials) {
				if (materials.count(m.second)) continue;
				std::wstring wMat(m.second.begin(), m.second.end());
				materials[m.second] = (UMaterialInterface*)Core__LoadObject::CallOriginal(
					ClassPreloader::GetClass("Class Engine.MaterialInterface"), nullptr,
					&wMat[0], nullptr, 0, nullptr, 0);
				if (!materials[m.second]) {
					Logger::Log("mapsave", "[mapsave] material %s did not load, mesh default used\n", m.second.c_str());
				}
			}
			if (p.Kind != "mesh" || meshes.count(p.Mesh)) continue;
			std::wstring wMesh(p.Mesh.begin(), p.Mesh.end());
			meshes[p.Mesh] = (UStaticMesh*)Core__LoadObject::CallOriginal(
				ClassPreloader::GetClass("Class Engine.StaticMesh"), nullptr,
				&wMesh[0], nullptr, 0, nullptr, 0);
		}
	}
	*isClient = savedIsClient;
	*useSeekFree = savedUseSeekFree;

	if (!haveMaterials) {
		Logger::Log("mapsave", "[mapsave] FAILED: engine materials did not load\n");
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

	ULevel* level = FindLevel(world);
	if (!level) return;

	ULevel* donor = nullptr;
	if (donorPkg) {
		void* donorWorld = kStaticFindObjectFast(nullptr, donorPkg, worldName.Index, 0, 0, 0, 0, 0);
		donor = donorWorld ? FindLevel(donorWorld) : nullptr;
		if (!donor) {
			Logger::Log("mapsave", "[mapsave] FAILED: donor map has no usable level\n");
			return;
		}
	}

	if (!placements.empty()) {
		for (const auto& m : meshes) {
			Logger::Log("mapsave", "[mapsave] mesh %s = %p\n", m.first.c_str(), m.second);
			if (!m.second) {
				Logger::Log("mapsave", "[mapsave] FAILED: mesh did not load\n");
				return;
			}
		}
		if (!ApplyPlacements(level, donor, placements, meshes, materials)) return;
	}
	SetWorldInfo(level);

	Logger::Log("mapsave", "[mapsave] saving world=%p to %ls\n", world, dst.c_str());
	// Decal pre-save frees the stored receiver geometry unless GIsUCC is set.
	int* const isUcc = Globals::Get().GIsUCC;
	const int savedIsUcc = *isUcc;
	*isUcc = 1;
	// Terrain pre-save compiles shaders missing from the cache, which crashes on a
	// server; the map does not need them.
	const int savedMinimalShaders = *kGForceMinimalShaderCompilation;
	*kGForceMinimalShaderCompilation = 1;
	int ok = 0;
	{
		ScopedPatches keep(kKeepSeparateBulkData);
		Logger::Log("mapsave", "[mapsave] keep separate bulk data=%d\n", keep.IsApplied() ? 1 : 0);
		if (keep.IsApplied()) ok = kSavePackage(pkg, world, 0ULL, dst.c_str(), *kGWarn, nullptr, 0, 0, 0);
	}
	*kGForceMinimalShaderCompilation = savedMinimalShaders;
	*isUcc = savedIsUcc;
	Logger::Log("mapsave", "[mapsave] SavePackage returned %d flags=0x%08X\n", ok, PackageFlags(pkg));
}
