// Test_DungeonTileSetBuildAssets.cpp — what a tile actor's build with a tile set loads (G359).
//
// UDungeonTileSet::GetBuildAssets names what FDungeonTileMapper::MapToTiles and ADungeonActor::BeginBuild load, for a caller
// that loads it ahead in the background (VoxelWorldPOI's tiled dungeons) so the build's first step loads nothing itself.
//
// - Dungeon.TileSet.BuildAssets: the rules. A tile set with no geometry names nothing. A slot's module names itself and,
//   once in memory, its elements' meshes and material overrides, not the slot's mesh; a module with no element mesh names
//   the slot's mesh too (the mapper falls back to it); the staircase's slot names its mesh, never its module; a variant
//   with a weight of 0 names nothing; a room-type override's slot is named; a module not in memory names only itself and
//   the list is not whole until it is (the second round). Then the list is complete: with a tile set of engine shapes and
//   a module, after loading what the list names, every piece the build places and every element mesh and material it
//   resolves is in the list and in memory before BeginBuild, and the build (BeginBuild and every batch) starts no
//   synchronous package load (FCoreDelegates::OnSyncLoadPackage).

#include "Misc/AutomationTest.h"
#include "DungeonActor.h"
#include "DungeonConfiguration.h"
#include "DungeonTileMapper.h"
#include "DungeonTileModule.h"
#include "DungeonTileSet.h"
#include "DungeonTypes.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Materials/MaterialInterface.h"
#include "Misc/CoreDelegates.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace DungeonTileSetBuildAssetsTest
{
	const TCHAR* PlanePath = TEXT("/Engine/BasicShapes/Plane.Plane");
	const TCHAR* CylinderPath = TEXT("/Engine/BasicShapes/Cylinder.Cylinder");
	const TCHAR* ConePath = TEXT("/Engine/BasicShapes/Cone.Cone");
	const TCHAR* SpherePath = TEXT("/Engine/BasicShapes/Sphere.Sphere");
	const TCHAR* CubePath = TEXT("/Engine/BasicShapes/Cube.Cube");
	const TCHAR* MaterialPath = TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial");
	// Names never loaded: GetBuildAssets reads soft references, it loads nothing.
	const TCHAR* NeverPlacedPath = TEXT("/Engine/G359Test/SM_NeverPlaced.SM_NeverPlaced");
	const TCHAR* StairModulePath = TEXT("/Engine/G359Test/DM_StairNever.DM_StairNever");
	const TCHAR* NotLoadedModulePath = TEXT("/Engine/G359Test/DM_NotLoaded.DM_NotLoaded");
	const TCHAR* OverrideMeshPath = TEXT("/Engine/G359Test/SM_BossFloor.SM_BossFloor");
	const TCHAR* FallbackMeshPath = TEXT("/Engine/G359Test/SM_WallFallback.SM_WallFallback");

	TSoftObjectPtr<UStaticMesh> Mesh(const TCHAR* Path) { return TSoftObjectPtr<UStaticMesh>(FSoftObjectPath(Path)); }

	/** A module in memory: a cylinder with a material override, a sphere, and an element with no mesh (skipped). */
	UDungeonTileModule* MakeModule()
	{
		UDungeonTileModule* Module = NewObject<UDungeonTileModule>();
		FDungeonModuleElement& A = Module->Elements.AddDefaulted_GetRef();
		A.Mesh = Mesh(CylinderPath);
		A.MaterialOverride = TSoftObjectPtr<UMaterialInterface>(FSoftObjectPath(MaterialPath));
		FDungeonModuleElement& B = Module->Elements.AddDefaulted_GetRef();
		B.Mesh = Mesh(SpherePath);
		B.RelativeTransform = FTransform(FVector(0.0, 0.0, 100.0));
		Module->Elements.AddDefaulted(); // no mesh
		return Module;
	}

	bool Has(const TArray<FSoftObjectPath>& List, const TCHAR* Path) { return List.Contains(FSoftObjectPath(Path)); }
	bool Has(const TArray<FSoftObjectPath>& List, const UObject* Object) { return Object && List.Contains(FSoftObjectPath(Object)); }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDungeonTileSetBuildAssetsTest, "Dungeon.TileSet.BuildAssets",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FDungeonTileSetBuildAssetsTest::RunTest(const FString& Parameters)
{
	using namespace DungeonTileSetBuildAssetsTest;

	// 1. Nothing to load: a tile set with no slot names nothing, and the list is whole.
	{
		UDungeonTileSet* Empty = NewObject<UDungeonTileSet>();
		Empty->Slots.Empty();
		TArray<FSoftObjectPath> List;
		TestTrue(TEXT("No geometry: the list is whole"), Empty->GetBuildAssets(List));
		TestEqual(TEXT("... and names nothing"), List.Num(), 0);
	}

	// 2. The rules, over soft names (nothing here is loaded).
	UDungeonTileModule* Module = MakeModule();
	Module->AddToRoot();
	UDungeonTileModule* EmptyModule = NewObject<UDungeonTileModule>();
	EmptyModule->AddToRoot();
	{
		UDungeonTileSet* TileSet = NewObject<UDungeonTileSet>();
		TileSet->Slots.Empty();
		FDungeonTileSlot& Floor = TileSet->Slots.Add(EDungeonTileType::RoomFloor);
		Floor.Module = Module;
		Floor.Mesh = Mesh(PlanePath); // replaced by the module: not loaded
		FDungeonTileSlot& Hall = TileSet->Slots.Add(EDungeonTileType::HallwayFloor);
		Hall.Mesh = Mesh(CylinderPath);
		FDungeonTileVariant& Cone = Hall.Variants.AddDefaulted_GetRef();
		Cone.Mesh = Mesh(ConePath);
		FDungeonTileVariant& Never = Hall.Variants.AddDefaulted_GetRef();
		Never.Mesh = Mesh(NeverPlacedPath);
		Never.Weight = 0.0f; // never placed
		FDungeonTileSlot& Stairs = TileSet->Slots.Add(EDungeonTileType::StaircaseMesh);
		Stairs.Mesh = Mesh(ConePath);
		Stairs.Module = TSoftObjectPtr<UDungeonTileModule>(FSoftObjectPath(StairModulePath)); // the staircase takes no module
		FDungeonTileSlot& Wall = TileSet->Slots.Add(EDungeonTileType::WallSegment);
		Wall.Module = EmptyModule; // no element mesh: the mapper fits the slot's mesh
		Wall.Mesh = Mesh(FallbackMeshPath);
		TileSet->RoomTypeOverrides.FindOrAdd(EDungeonRoomType::Boss).Slots.FindOrAdd(EDungeonTileType::RoomFloor).Mesh = Mesh(OverrideMeshPath);

		TArray<FSoftObjectPath> List;
		const bool bWhole = TileSet->GetBuildAssets(List);
		for (const FSoftObjectPath& Name : List)
		{
			AddInfo(FString::Printf(TEXT("named %s"), *Name.ToString()));
		}
		TestTrue(TEXT("Every module in memory: the list is whole"), bWhole);
		TestTrue(TEXT("A slot's module is named"), Has(List, Module));
		TestTrue(TEXT("... its elements' meshes"), Has(List, CylinderPath) && Has(List, SpherePath));
		TestTrue(TEXT("... and an element's material override"), Has(List, MaterialPath));
		TestFalse(TEXT("... not the slot's own mesh, which the module replaces"), Has(List, PlanePath));
		TestTrue(TEXT("A variant with a weight is named"), Has(List, ConePath));
		TestFalse(TEXT("A variant with a weight of 0 is not"), Has(List, NeverPlacedPath));
		TestFalse(TEXT("The staircase's module is not (the staircase is always its mesh)"), Has(List, StairModulePath));
		TestTrue(TEXT("A module with no element mesh is named"), Has(List, EmptyModule));
		TestTrue(TEXT("... with the slot's mesh it falls back to"), Has(List, FallbackMeshPath));
		TestTrue(TEXT("A room-type override's slot is named"), Has(List, OverrideMeshPath));
		const TSet<FSoftObjectPath> Unique(List);
		TestEqual(TEXT("Each name once"), Unique.Num(), List.Num());

		// 3. A module not in memory yet names only itself, and the list is not whole until it loads.
		TileSet->Slots.FindOrAdd(EDungeonTileType::RoomCeiling).Module = TSoftObjectPtr<UDungeonTileModule>(FSoftObjectPath(NotLoadedModulePath));
		TArray<FSoftObjectPath> Round;
		TestFalse(TEXT("A module not in memory: the list is not whole"), TileSet->GetBuildAssets(Round));
		TestTrue(TEXT("... the module is named (the first round)"), Has(Round, NotLoadedModulePath));
		TestEqual(TEXT("... and nothing of it besides"), Round.Num(), List.Num() + 1);
	}

	// 4. The list is complete: after it is loaded, a build performs no synchronous load and finds every asset in memory.
	UDungeonConfiguration* Config = NewObject<UDungeonConfiguration>();
	Config->AddToRoot();
	Config->GridSize = FIntVector(12, 12, 3);
	Config->RoomCount = 5;
	Config->MinRoomSize = FIntVector(2, 2, 1);
	Config->MaxRoomSize = FIntVector(3, 3, 1);
	Config->RoomBuffer = 1;
	Config->bUseFixedSeed = true;
	Config->FixedSeed = 4242;
	UDungeonTileSet* TileSet = NewObject<UDungeonTileSet>();
	TileSet->AddToRoot();
	TileSet->Slots.Empty();
	TileSet->Slots.Add(EDungeonTileType::RoomFloor).Module = Module;
	FDungeonTileSlot& Hall = TileSet->Slots.Add(EDungeonTileType::HallwayFloor);
	Hall.Mesh = Mesh(CylinderPath);
	Hall.Variants.AddDefaulted_GetRef().Mesh = Mesh(ConePath);
	TileSet->Slots.Add(EDungeonTileType::StaircaseMesh).Mesh = Mesh(ConePath);
	TileSet->Slots.Add(EDungeonTileType::RoomCeiling).Mesh = Mesh(SpherePath);
	TileSet->Slots.Add(EDungeonTileType::HallwayCeiling).Mesh = Mesh(SpherePath);
	FDungeonTileSlot& Wall = TileSet->Slots.Add(EDungeonTileType::WallSegment);
	Wall.Module = EmptyModule;
	Wall.Mesh = Mesh(CubePath);
	TileSet->Slots.Add(EDungeonTileType::DoorFrame).Mesh = Mesh(CubePath);
	TileSet->Slots.Add(EDungeonTileType::EntranceFrame).Mesh = Mesh(CubePath);

	// The caller's rounds (here loaded in the test itself): ask, load what is named, ask again until the list is whole.
	TArray<FSoftObjectPath> List;
	int32 Rounds = 0;
	for (bool bWhole = false; !bWhole && Rounds < 4; ++Rounds)
	{
		bWhole = TileSet->GetBuildAssets(List);
		for (const FSoftObjectPath& Name : List)
		{
			Name.TryLoad();
		}
	}
	TestEqual(TEXT("The list is whole in one round (the module is in memory)"), Rounds, 1);
	TArray<UObject*> Held;
	bool bAllInMemory = true;
	for (const FSoftObjectPath& Name : List)
	{
		UObject* Object = Name.ResolveObject();
		bAllInMemory &= Object != nullptr;
		Held.Add(Object);
	}
	TestTrue(TEXT("Every name loaded (in memory before BeginBuild)"), bAllInMemory);

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("DungeonTileSetBuildAssets"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);
	const FTransform Xf(FVector(0.0, 0.0, 300.0));
	ADungeonActor* Actor = World->SpawnActorDeferred<ADungeonActor>(ADungeonActor::StaticClass(), Xf);
	if (TestNotNull(TEXT("The tile actor spawns"), Actor))
	{
		Actor->DungeonConfig = Config;
		Actor->TileSet = TileSet;
		Actor->Seed = 4242;
		Actor->bSpawnInteractables = false;
		Actor->FinishSpawning(Xf);

		TArray<FString> SyncLoads;
		const FDelegateHandle Counter = FCoreDelegates::OnSyncLoadPackage.AddLambda([&SyncLoads](const FString& Package) { SyncLoads.Add(Package); });
		const bool bBegun = Actor->BeginBuild();
		while (Actor->BuildNextBatches(0.0))
		{
		}
		FCoreDelegates::OnSyncLoadPackage.Remove(Counter);
		TestTrue(TEXT("The build begins and ends"), bBegun && Actor->HasDungeon() && !Actor->IsBuildPending());
		for (const FString& Package : SyncLoads)
		{
			AddError(FString::Printf(TEXT("The build loaded %s synchronously"), *Package));
		}
		TestEqual(TEXT("No synchronous load in the build"), SyncLoads.Num(), 0);

		// Every piece the mapper placed and every element the batches resolved is named.
		const FDungeonTileMapResult& TileMap = Actor->GetTileMap();
		int32 Placed = 0, ModulePieces = 0, Missing = 0;
		for (int32 TypeIdx = 0; TypeIdx < FDungeonTileMapResult::TypeCount; ++TypeIdx)
		{
			for (const int32 PieceId : TileMap.PieceIds[TypeIdx])
			{
				if (!TileMap.Pieces.IsValidIndex(PieceId))
				{
					continue;
				}
				++Placed;
				const FDungeonTilePiece& Piece = TileMap.Pieces[PieceId];
				TArray<FSoftObjectPath> Needed;
				if (!Piece.Module.IsNull())
				{
					++ModulePieces;
					Needed.Add(Piece.Module.ToSoftObjectPath());
					for (const FDungeonModuleElement& Element : Piece.Module.Get()->Elements)
					{
						if (!Element.Mesh.IsNull())
						{
							Needed.Add(Element.Mesh.ToSoftObjectPath());
							if (!Element.MaterialOverride.IsNull())
							{
								Needed.Add(Element.MaterialOverride.ToSoftObjectPath());
							}
						}
					}
				}
				else
				{
					Needed.Add(Piece.Mesh.ToSoftObjectPath());
				}
				for (const FSoftObjectPath& Name : Needed)
				{
					if (!List.Contains(Name))
					{
						++Missing;
						AddError(FString::Printf(TEXT("Placed but not named: %s"), *Name.ToString()));
					}
				}
			}
		}
		AddInfo(FString::Printf(TEXT("%d placements, %d of them a module's, %d batches, %d names"), Placed, ModulePieces,
			Actor->GetBuildBatchCount(), List.Num()));
		TestTrue(TEXT("Placements (non-vacuous)"), Placed > 0);
		TestTrue(TEXT("... a module's among them"), ModulePieces > 0);
		TestEqual(TEXT("Every placed piece and element named"), Missing, 0);
	}

	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(false);
	Config->RemoveFromRoot();
	TileSet->RemoveFromRoot();
	Module->RemoveFromRoot();
	EmptyModule->RemoveFromRoot();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
