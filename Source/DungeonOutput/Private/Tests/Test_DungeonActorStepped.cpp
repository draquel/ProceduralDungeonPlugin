// Test_DungeonActorStepped.cpp — the tile actor's build over several calls (G280).
//
// ADungeonActor::BeginBuild generates and maps the dungeon and resolves its render batches; BuildNextBatches makes their
// instanced components a few a call against a deadline; GenerateDungeon is the two in one call.
//
// - Dungeon.TileActor.SteppedBuild: a tileset with a different engine shape per slot group (five batches). BeginBuild
//   makes no component and leaves the build pending (HasDungeon false); a call with a passed deadline makes exactly one
//   batch, the walkable ones (floors, stairs) first; a deadline far ahead makes the rest in one call; the stepped build's
//   tile digest is the one-call build's. A tile hidden while its batch is not made yet comes out hidden (the same digest
//   as a one-call build hidden after). ClearDungeon mid-build drops the build and every component, and destroying the
//   actor mid-build leaves no tile component registered in the world. BeginBuild over a pending build starts again and
//   ends with the same tiles.

#include "Misc/AutomationTest.h"
#include "DungeonActor.h"
#include "DungeonConfiguration.h"
#include "DungeonTileMapper.h"
#include "DungeonTileSet.h"
#include "DungeonTypes.h"
#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "UObject/UObjectIterator.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace DungeonActorSteppedTest
{
	const TCHAR* PlanePath = TEXT("/Engine/BasicShapes/Plane.Plane");
	const TCHAR* CylinderPath = TEXT("/Engine/BasicShapes/Cylinder.Cylinder");
	const TCHAR* ConePath = TEXT("/Engine/BasicShapes/Cone.Cone");
	const TCHAR* SpherePath = TEXT("/Engine/BasicShapes/Sphere.Sphere");
	const TCHAR* CubePath = TEXT("/Engine/BasicShapes/Cube.Cube");

	/** Room floors a plane, hallway floors a cylinder, stairs a cone (walkable); ceilings a sphere, walls and frames a cube. */
	UDungeonTileSet* MakeTileSet()
	{
		UDungeonTileSet* TileSet = NewObject<UDungeonTileSet>();
		auto Set = [TileSet](EDungeonTileType Type, const TCHAR* Path)
		{
			TileSet->Slots.FindOrAdd(Type).Mesh = TSoftObjectPtr<UStaticMesh>(FSoftObjectPath(Path));
		};
		Set(EDungeonTileType::RoomFloor, PlanePath);
		Set(EDungeonTileType::HallwayFloor, CylinderPath);
		Set(EDungeonTileType::StaircaseMesh, ConePath);
		Set(EDungeonTileType::RoomCeiling, SpherePath);
		Set(EDungeonTileType::HallwayCeiling, SpherePath);
		Set(EDungeonTileType::WallSegment, CubePath);
		Set(EDungeonTileType::DoorFrame, CubePath);
		Set(EDungeonTileType::EntranceFrame, CubePath);
		return TileSet;
	}

	bool IsWalkableMesh(const UStaticMesh* Mesh)
	{
		const FString Path = Mesh ? Mesh->GetPathName() : FString();
		return Path == PlanePath || Path == CylinderPath || Path == ConePath;
	}

	/** The actor's tile components that are registered. */
	TArray<UHierarchicalInstancedStaticMeshComponent*> Registered(const ADungeonActor& Actor)
	{
		TArray<UHierarchicalInstancedStaticMeshComponent*> Components;
		Actor.GetComponents(Components);
		Components.RemoveAll([](const UHierarchicalInstancedStaticMeshComponent* C) { return !C->IsRegistered(); });
		return Components;
	}

	/** Every registered instanced component of a world, whoever owns it. */
	int32 RegisteredInWorld(const UWorld* World)
	{
		int32 Count = 0;
		for (TObjectIterator<UHierarchicalInstancedStaticMeshComponent> It; It; ++It)
		{
			Count += (IsValid(*It) && It->GetWorld() == World && It->IsRegistered()) ? 1 : 0;
		}
		return Count;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDungeonTileActorSteppedBuildTest, "Dungeon.TileActor.SteppedBuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FDungeonTileActorSteppedBuildTest::RunTest(const FString& Parameters)
{
	using namespace DungeonActorSteppedTest;

	UDungeonConfiguration* Config = NewObject<UDungeonConfiguration>();
	Config->AddToRoot();
	Config->GridSize = FIntVector(12, 12, 3);
	Config->RoomCount = 5;
	Config->MinRoomSize = FIntVector(2, 2, 1);
	Config->MaxRoomSize = FIntVector(3, 3, 1);
	Config->RoomBuffer = 1;
	Config->bUseFixedSeed = true;
	Config->FixedSeed = 4242;
	UDungeonTileSet* TileSet = MakeTileSet();
	TileSet->AddToRoot();

	UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, TEXT("DungeonActorStepped"));
	FWorldContext& Context = GEngine->CreateNewWorldContext(EWorldType::Game);
	Context.SetCurrentWorld(World);

	const FTransform Xf(FVector(1000.0, -2000.0, 300.0));
	auto Spawn = [&]() -> ADungeonActor*
	{
		ADungeonActor* Actor = World->SpawnActorDeferred<ADungeonActor>(ADungeonActor::StaticClass(), Xf);
		if (Actor)
		{
			Actor->DungeonConfig = Config;
			Actor->TileSet = TileSet;
			Actor->Seed = 4242;
			Actor->bSpawnInteractables = false;
			Actor->FinishSpawning(Xf);
		}
		return Actor;
	};

	// The one-call build: the reference.
	ADungeonActor* OneCall = Spawn();
	if (!TestNotNull(TEXT("The one-call actor spawns"), OneCall))
	{
		GEngine->DestroyWorldContext(World);
		World->DestroyWorld(false);
		Config->RemoveFromRoot();
		TileSet->RemoveFromRoot();
		return false;
	}
	OneCall->GenerateDungeon();
	const uint32 OneCallDigest = OneCall->ComputeTileDigest();
	const int32 Batches = OneCall->GetBuildBatchCount();
	TestTrue(TEXT("The one-call build has its dungeon"), OneCall->HasDungeon() && !OneCall->IsBuildPending());
	TestTrue(FString::Printf(TEXT("Five batches (floors, hallway floors, stairs, ceilings, walls): %d"), Batches), Batches == 5);
	TestEqual(TEXT("... one registered component each"), Registered(*OneCall).Num(), Batches);
	TestNotEqual(TEXT("A digest (non-vacuous)"), OneCallDigest, 0u);
	const TArray<FTransform>& Stairs = OneCall->GetTileMap().Transforms[static_cast<int32>(EDungeonTileType::StaircaseMesh)];
	TestTrue(TEXT("Stairs in the dungeon (their batch comes after the walls' in the tile types' order)"), Stairs.Num() > 0);

	// Stepped: BeginBuild makes nothing; each call with a passed deadline makes one batch, the walkable ones first.
	ADungeonActor* Stepped = Spawn();
	if (TestNotNull(TEXT("The stepped actor spawns"), Stepped) && TestTrue(TEXT("BeginBuild"), Stepped->BeginBuild()))
	{
		TestTrue(TEXT("Pending after BeginBuild"), Stepped->IsBuildPending());
		TestFalse(TEXT("... no dungeon yet"), Stepped->HasDungeon());
		TestEqual(TEXT("... no component yet"), Registered(*Stepped).Num(), 0);
		TestEqual(TEXT("... the same batches as the one-call build"), Stepped->GetBuildBatchCount(), Batches);
		TestTrue(TEXT("... the tile map in hand"), Stepped->GetTileMap().GetTotalInstanceCount() > 0);

		bool bWalkableOrder = true;
		bool bOnePerCall = true;
		bool bSeenOther = false;
		int32 Calls = 0;
		bool bMore = true;
		while (bMore && Calls < Batches + 2)
		{
			const int32 Before = Registered(*Stepped).Num();
			TArray<UHierarchicalInstancedStaticMeshComponent*> BeforeSet = Registered(*Stepped);
			bMore = Stepped->BuildNextBatches(0.0);
			++Calls;
			TArray<UHierarchicalInstancedStaticMeshComponent*> After = Registered(*Stepped);
			bOnePerCall &= After.Num() == Before + 1;
			for (UHierarchicalInstancedStaticMeshComponent* C : After)
			{
				if (!BeforeSet.Contains(C))
				{
					const bool bWalkable = IsWalkableMesh(C->GetStaticMesh());
					bWalkableOrder &= !(bWalkable && bSeenOther);
					bSeenOther |= !bWalkable;
				}
			}
			TestEqual(FString::Printf(TEXT("Call %d: the built count"), Calls), Stepped->GetBuiltBatchCount(), Calls);
			if (bMore)
			{
				TestFalse(FString::Printf(TEXT("Call %d: still no dungeon"), Calls), Stepped->HasDungeon());
			}
		}
		TestEqual(TEXT("One call per batch with a passed deadline"), Calls, Batches);
		TestTrue(TEXT("... each call made exactly one component"), bOnePerCall);
		TestTrue(TEXT("... the walkable batches (floors, stairs) before any other"), bWalkableOrder);
		TestTrue(TEXT("Ended: the dungeon, nothing pending"), Stepped->HasDungeon() && !Stepped->IsBuildPending());
		TestEqual(TEXT("The stepped build's digest is the one-call build's"), Stepped->ComputeTileDigest(), OneCallDigest);
		TestFalse(TEXT("A call after the end makes nothing"), Stepped->BuildNextBatches(0.0));
		TestEqual(TEXT("... and adds no component"), Registered(*Stepped).Num(), Batches);
		Stepped->Destroy();
	}

	// A deadline far ahead makes every batch in one call.
	ADungeonActor* Budget = Spawn();
	if (TestNotNull(TEXT("The budget actor spawns"), Budget) && TestTrue(TEXT("BeginBuild (budget)"), Budget->BeginBuild()))
	{
		TestFalse(TEXT("A deadline far ahead: done in one call"), Budget->BuildNextBatches(FPlatformTime::Seconds() + 1000.0));
		TestEqual(TEXT("... every batch made"), Budget->GetBuiltBatchCount(), Batches);
		TestEqual(TEXT("... the same digest"), Budget->ComputeTileDigest(), OneCallDigest);
		Budget->Destroy();
	}

	// A tile hidden while its batch is not made yet comes out hidden: the one-call build hidden after it, the same tiles.
	const int32 WallCount = OneCall->GetTileMap().Transforms[static_cast<int32>(EDungeonTileType::WallSegment)].Num();
	if (TestTrue(TEXT("Walls to hide (non-vacuous)"), WallCount > 1))
	{
		const int32 WallIndex = WallCount / 2;
		TestTrue(TEXT("The one-call build hides a wall"), OneCall->SetTileInstanceHidden(EDungeonTileType::WallSegment, WallIndex, true));
		const uint32 HiddenDigest = OneCall->ComputeTileDigest();
		TestNotEqual(TEXT("... which changes its digest"), HiddenDigest, OneCallDigest);

		ADungeonActor* Hide = Spawn();
		if (TestNotNull(TEXT("The hide actor spawns"), Hide) && TestTrue(TEXT("BeginBuild (hide)"), Hide->BeginBuild()))
		{
			Hide->BuildNextBatches(0.0); // the first batch: a floor's, not the walls'
			TestTrue(TEXT("A wall hidden mid-build, its batch not made"),
				Hide->SetTileInstanceHidden(EDungeonTileType::WallSegment, WallIndex, true));
			Hide->FinishBuild();
			TestEqual(TEXT("... comes out hidden: the hidden one-call build's digest"), Hide->ComputeTileDigest(), HiddenDigest);
			Hide->Destroy();
		}
		OneCall->SetTileInstanceHidden(EDungeonTileType::WallSegment, WallIndex, false);
		TestEqual(TEXT("Shown again: the one-call digest"), OneCall->ComputeTileDigest(), OneCallDigest);
	}

	// ClearDungeon mid-build drops the build and its components.
	ADungeonActor* Clear = Spawn();
	if (TestNotNull(TEXT("The clear actor spawns"), Clear) && TestTrue(TEXT("BeginBuild (clear)"), Clear->BeginBuild()))
	{
		Clear->BuildNextBatches(0.0);
		Clear->BuildNextBatches(0.0);
		TestEqual(TEXT("Two components before the clear"), Registered(*Clear).Num(), 2);
		Clear->ClearDungeon();
		TestFalse(TEXT("Cleared: nothing pending"), Clear->IsBuildPending());
		TestFalse(TEXT("... no dungeon"), Clear->HasDungeon());
		TestEqual(TEXT("... no component"), Registered(*Clear).Num(), 0);
		TestFalse(TEXT("... and a call makes none"), Clear->BuildNextBatches(0.0));
		TestEqual(TEXT("... still none"), Registered(*Clear).Num(), 0);

		// BeginBuild over a pending build starts again and ends with the same tiles.
		TestTrue(TEXT("BeginBuild again"), Clear->BeginBuild());
		Clear->BuildNextBatches(0.0);
		TestTrue(TEXT("BeginBuild over a pending build"), Clear->BeginBuild());
		TestEqual(TEXT("... starts with no component"), Registered(*Clear).Num(), 0);
		Clear->FinishBuild();
		TestEqual(TEXT("... and ends with the one-call build's tiles"), Clear->ComputeTileDigest(), OneCallDigest);
		Clear->Destroy();
	}

	// Destroying the actor mid-build leaves no tile component registered in the world.
	OneCall->Destroy();
	ADungeonActor* Doomed = Spawn();
	if (TestNotNull(TEXT("The destroyed actor spawns"), Doomed) && TestTrue(TEXT("BeginBuild (destroy)"), Doomed->BeginBuild()))
	{
		Doomed->BuildNextBatches(0.0);
		Doomed->BuildNextBatches(0.0);
		TestEqual(TEXT("Two components registered in the world mid-build"), RegisteredInWorld(World), 2);
		Doomed->Destroy();
		TestEqual(TEXT("Destroyed mid-build: no tile component registered in the world"), RegisteredInWorld(World), 0);
	}

	GEngine->DestroyWorldContext(World);
	World->DestroyWorld(false);
	Config->RemoveFromRoot();
	TileSet->RemoveFromRoot();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
