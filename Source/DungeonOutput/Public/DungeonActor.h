#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "DungeonTypes.h"
#include "DungeonTileMapper.h"
#include "DungeonCoverage.h"
#include "DungeonActor.generated.h"

class UDungeonConfiguration;
class UDungeonTileSet;
class UHierarchicalInstancedStaticMeshComponent;
class UBoxComponent;
class UPostProcessComponent;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FOnDungeonInteractableSpawned, ADungeonActor*, Dungeon, AActor*, Interactable, bool, bIsDoor);

/**
 * Blueprint-exposed actor that generates and displays a dungeon.
 * Place in a level, assign a DungeonConfiguration and TileSet, then call GenerateDungeon.
 * Uses one HISMC per tile type for efficient instanced rendering.
 *
 * The tiles are the visual half. The gameplay half — door leaves in the Doorway openings and
 * torches on the wall-light fixtures the mapper emits — are ACTORS, because they move, hold
 * state, replicate and take interactions, none of which an instance can do. In a game world the
 * actor spawns them itself on authority after every build (bSpawnInteractables, DoorActorClass /
 * WallLightActorClass, see IDungeonInteractable); a game layer that keeps its own records (the
 * POI system) turns that off and hangs its own subclasses from GetTileMap().
 */
UCLASS(BlueprintType, Blueprintable, meta = (DisplayName = "Dungeon Actor"))
class DUNGEONOUTPUT_API ADungeonActor : public AActor
{
	GENERATED_BODY()

public:
	ADungeonActor();

	/** Dungeon generation parameters. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon")
	TObjectPtr<UDungeonConfiguration> DungeonConfig;

	/** Mesh mapping for tile visualization. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon")
	TObjectPtr<UDungeonTileSet> TileSet;

	/**
	 * Random seed. A non-zero value is always used as-is. 0 = use the config's FixedSeed when its
	 * bUseFixedSeed is on, otherwise the current time (see UDungeonConfiguration::ResolveSeed).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon")
	int64 Seed = 0;

	/**
	 * Leave the entrance opening unbuilt so a stitched passage (e.g. a voxel shaft or side
	 * tunnel) can enter the entrance room: the lid, floor or wall of the opening cell per the
	 * dungeon's entrance approach. Leave off for standalone dungeons.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon")
	bool bOpenEntranceOpening = false;

	/**
	 * Lay the tiles out in the actor's own frame (rotation included) instead of the world's: the tile map is built at a
	 * zero origin and every instance, door, torch and the entrance position is relative to the actor. A dungeon on a
	 * planet stands on local up this way (spherical Phase 5: a POI dungeon in its pad's tangent frame). Off (the default):
	 * the tiles are in world space from the actor's location and the actor's rotation is ignored, as before. The debug
	 * drawing assumes an unrotated actor.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon")
	bool bMapInActorFrame = false;

	/**
	 * Generate with EntranceOverride instead of the config's Entrance spec. A tile actor dressing
	 * a voxel-stamped dungeon MUST use the same spec the stamp was generated with, or it rebuilds
	 * a different layout over the carved voids (the spec changes room placement).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon")
	bool bUseEntranceOverride = false;

	/** The entrance approach to honour when bUseEntranceOverride is set (see FDungeonEntranceSpec). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon", meta = (EditCondition = "bUseEntranceOverride"))
	FDungeonEntranceSpec EntranceOverride;

	/** Generate the dungeon and create tile geometry, all in this call (BeginBuild, then FinishBuild). */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Dungeon|Actor")
	void GenerateDungeon();

	/**
	 * Start a build whose tile components are made over several calls: the previous build cleared, the dungeon generated
	 * and mapped (BuildDungeon), its instances resolved into render batches (their meshes loaded and held), and no
	 * component made yet. Make them with BuildNextBatches (a few a call) or FinishBuild (the rest at once). The batches
	 * whose instances a pawn walks on (floors, stairs) come first. Until the last batch is made the build is pending:
	 * HasDungeon() is false, the tile map is in hand (GetTileMap) and SetTileInstanceHidden applies to batches not made
	 * yet as they are made. GenerateDungeon is this and FinishBuild in one call: the same components, the same instances.
	 * @return False (with a log) when the configuration or the tileset is missing or has no valid mesh; nothing is pending then.
	 */
	bool BeginBuild();

	/**
	 * Make the pending build's next batches (an instanced component each: made, filled and registered) until
	 * DeadlineSeconds (FPlatformTime::Seconds) has passed, at least one a call. The call that makes the last batch ends
	 * the build (HasDungeon, the interior post-process, the interactables when bSpawnInteractables).
	 * @param DeadlineSeconds When to stop making batches; one is always made
	 * @return True while batches are left (call again), false when the build ended or none was pending
	 */
	bool BuildNextBatches(double DeadlineSeconds);

	/** Make every batch the pending build has left and end it (no-op when none is pending). */
	void FinishBuild();

	/** @return True between BeginBuild and the call that makes its last batch. */
	bool IsBuildPending() const { return bBuildPending; }

	/** @return The render batches of the current build (or the last one); one instanced component each once made. */
	int32 GetBuildBatchCount() const { return BuildBatches.Num(); }

	/**
	 * @param BatchIndex A batch of the current build, in the order its components are made
	 * @return True when a pawn walks on its instances (a floor or a stair): these batches are made before the others
	 */
	bool IsBuildBatchWalkable(int32 BatchIndex) const { return BuildBatches.IsValidIndex(BatchIndex) && BuildBatches[BatchIndex].bWalkable; }

	/** @return How many of the current build's batches have their component. */
	int32 GetBuiltBatchCount() const { return NextBuildBatch; }

	/** @return The milliseconds BeginBuild took (the generation, the mapping and the batches resolved). */
	double GetBuildBeginMs() const { return BuildBeginMs; }

	/** @return The longest single batch of the current build so far, in milliseconds (made, filled and registered). */
	double GetLongestBatchMs() const { return LongestBatchMs; }

	/**
	 * A digest of the built tiles: per component, ordered by its mesh and material, every instance's world transform in
	 * the order it was added (location to a hundredth of a unit, rotation and scale to 1e-4), CRC32. Two builds of the
	 * same dungeon have the same digest whatever path made their components. 0 with no component.
	 * @return The digest
	 */
	uint32 ComputeTileDigest() const;

	/** Destroy all tile geometry. */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Dungeon|Actor")
	void ClearDungeon();

	/** Set a random seed and regenerate. */
	UFUNCTION(BlueprintCallable, CallInEditor, Category = "Dungeon|Actor")
	void RandomizeSeed();

	/** Get the cached generation result. */
	UFUNCTION(BlueprintCallable, BlueprintPure, Category = "Dungeon|Actor")
	const FDungeonResult& GetDungeonResult() const { return CachedResult; }

	/** The tile map of the last GenerateDungeon (instances, openings, fixtures); empty before. */
	const FDungeonTileMapResult& GetTileMap() const { return CachedTileMap; }

	/**
	 * Hide or show one tile instance (a broken crate, feature 5) without rebuilding: the instance
	 * is collapsed to zero scale in every render batch it contributed to. Runs on every machine
	 * (gameplay replicates the decision, this applies it).
	 * @param Type          The tile type whose instance list holds it (FDungeonProp::TileType).
	 * @param InstanceIndex Index into that list (FDungeonProp::InstanceIndex).
	 * @param bHide         Collapse (true) or restore (false).
	 * @return False when no such instance was built.
	 */
	UFUNCTION(BlueprintCallable, Category = "Dungeon|Interactables")
	bool SetTileInstanceHidden(EDungeonTileType Type, int32 InstanceIndex, bool bHide);

	/**
	 * Spawn the gameplay half in a game world on authority: one DoorActorClass per Doorway opening
	 * (at its LeafHinge) and one WallLightActorClass per WallLight fixture (at its Anchor), each
	 * told its record through IDungeonInteractable, then OnInteractableSpawned. Runs automatically
	 * after GenerateDungeon when bSpawnInteractables is set; call it yourself after changing the
	 * classes. Previously spawned interactables are destroyed first.
	 * @return Number of actors spawned (0 outside a game world, without authority, or with no dungeon).
	 */
	UFUNCTION(BlueprintCallable, Category = "Dungeon|Interactables")
	int32 SpawnInteractables();

	/** Destroy every interactable this actor spawned (ClearDungeon and EndPlay do this). */
	UFUNCTION(BlueprintCallable, Category = "Dungeon|Interactables")
	void DestroyInteractables();

	/** Hang doors and wall lights automatically after each build (game worlds, authority). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon|Interactables")
	bool bSpawnInteractables = true;

	/** Door leaf actor per Doorway opening (ADungeonDoorActor or a subclass; implements IDungeonInteractable). None = no doors. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon|Interactables")
	TSubclassOf<AActor> DoorActorClass;

	/** Torch actor per WallLight fixture (ADungeonTorchActor or a subclass; implements IDungeonInteractable). None = no lights. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Dungeon|Interactables")
	TSubclassOf<AActor> WallLightActorClass;

	/** Fires on authority for each interactable right after its Setup call: set a remembered state here. */
	UPROPERTY(BlueprintAssignable, Category = "Dungeon|Interactables")
	FOnDungeonInteractableSpawned OnInteractableSpawned;

	/**
	 * THE dungeon build: generate (with or without an entrance override) and map to tiles. Every
	 * consumer that must agree with the tile actor's layout — the actor itself, and gameplay that
	 * hangs doors / lights from the mapper's openings and fixtures — goes through this one
	 * function with the same inputs, so no second caller can drift (the entrance-placement P3
	 * lesson: the spec changes room placement).
	 * @param Config        Generation parameters (required).
	 * @param TileSet       Tile geometry + wall profile + fixture rules (required).
	 * @param InSeed        Seed (0 = config fallback, see UDungeonConfiguration::ResolveSeed).
	 * @param bUseEntranceOverride Generate with EntranceOverride instead of the config's spec.
	 * @param EntranceOverride     The spec when overriding.
	 * @param bOpenEntranceOpening Leave the entrance opening unbuilt (see MapToTiles).
	 * @param WorldOffset   World-space offset of the grid origin (the tile actor's location).
	 * @param OutResult     The generated dungeon.
	 * @param OutTileMap    The mapped tiles, openings and fixtures.
	 * @return False (with a log) when Config or TileSet is missing.
	 */
	static bool BuildDungeon(UDungeonConfiguration* Config, const UDungeonTileSet* TileSet, int64 InSeed,
		bool bUseEntranceOverride, const FDungeonEntranceSpec& EntranceOverride, bool bOpenEntranceOpening,
		const FVector& WorldOffset, FDungeonResult& OutResult, FDungeonTileMapResult& OutTileMap);

	/** Get the world-space position of the entrance cell. */
	UFUNCTION(BlueprintCallable, BlueprintPure, Category = "Dungeon|Actor")
	FVector GetEntranceWorldPosition() const;

	/** Returns true if a dungeon has been generated. */
	UFUNCTION(BlueprintCallable, BlueprintPure, Category = "Dungeon|Actor")
	bool HasDungeon() const { return bHasDungeon; }

	/** Get total number of mesh instances across all tile types. */
	UFUNCTION(BlueprintCallable, BlueprintPure, Category = "Dungeon|Actor")
	int32 GetTotalInstanceCount() const;

	/**
	 * Light-tightness of the last build (E5): every needed wall / floor / ceiling matched against
	 * the placed pieces (see FDungeonCoverageReport). Empty before GenerateDungeon.
	 */
	UFUNCTION(BlueprintCallable, Category = "Dungeon|Coverage")
	FDungeonCoverageReport GetCoverageReport() const;

#if WITH_EDITORONLY_DATA
	/** Master toggle for debug visualization in the viewport. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization")
	bool bShowDebugVisualization = false;

	/** Show wireframe boxes for rooms (colored by type). */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowRooms = true;

	/** Show hallway path lines. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowHallways = true;

	/** Show Delaunay, MST, and final graph edges. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowGraphEdges = true;

	/** Show room labels at room centers. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowRoomLabels = true;

	/** Show entrance marker. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowEntrance = true;

	/** Show staircase directional arrows. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowStaircases = true;

	/** Show grid bounds wireframe. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowGridBounds = true;

	/** Mark uncovered / doubled boundaries from the coverage report (red boxes) and wall-light fixtures (yellow). */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization"))
	bool bShowCoverageProblems = true;

	/** Thickness of debug lines. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Debug Visualization", meta = (EditCondition = "bShowDebugVisualization", ClampMin = "0.5", ClampMax = "10.0"))
	float DebugLineThickness = 2.0f;

	/** Automatically regenerate when config, tileset, or seed changes. */
	UPROPERTY(EditAnywhere, Category = "Dungeon|Editor")
	bool bAutoRegenerate = true;
#endif

	// AActor interface
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Tick(float DeltaSeconds) override;
	virtual bool ShouldTickIfViewportsOnly() const override;

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif

private:
	/** The tile map's origin: zero in the actor's own frame (bMapInActorFrame), else the actor's world location. */
	FVector GetMapOrigin() const;

	UPROPERTY()
	FDungeonResult CachedResult;

	/** Openings and fixtures of the last build (not a UPROPERTY: rebuilt with the tiles). */
	FDungeonTileMapResult CachedTileMap;

	/** Live tile HISMs, keyed by render batch (mesh+material identity), one per unique batch. */
	UPROPERTY(Transient)
	TMap<FName, TObjectPtr<UHierarchicalInstancedStaticMeshComponent>> TileComponents;

	/** One render batch of a build: its mesh and material and its instances (the tile map's space), made into a component. */
	struct FBuildBatch
	{
		FName Key;
		UStaticMesh* Mesh = nullptr;              // held by BuildBatchAssets while the build is pending
		UMaterialInterface* Material = nullptr;   // null = the mesh's own
		TArray<FTransform> Instances;
		bool bWalkable = false;                   // holds a floor or a stair: made first
	};

	/** The current build's batches in the order they are made; NextBuildBatch is the next to make. */
	TArray<FBuildBatch> BuildBatches;
	int32 NextBuildBatch = 0;
	bool bBuildPending = false;
	double BuildBeginMs = 0.0;
	double LongestBatchMs = 0.0;

	/** The meshes and materials of the pending batches, held from BeginBuild until the build ends (they load by soft path). */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UObject>> BuildBatchAssets;

	/** Make one batch's component: made, filled in its own space and registered. */
	void MakeBatchComponent(FBuildBatch& Batch);

	/** The last batch made: the build's end (HasDungeon, the interior post-process, the log, the interactables). */
	void EndBuild();

	/** Where a (tile type, instance index) landed in the render batches (one entry per module element). */
	struct FTileInstanceRef
	{
		FName BatchKey;
		int32 BatchIndex = INDEX_NONE;
		FTransform Original;
	};
	TMap<int64, TArray<FTileInstanceRef>> InstanceLookup;
	static int64 InstanceLookupKey(int32 TypeIdx, int32 InstanceIndex) { return (static_cast<int64>(TypeIdx) << 32) | static_cast<uint32>(InstanceIndex); }

	/** The grid box the interior post-process is bounded to (E5). */
	UPROPERTY(VisibleAnywhere, Category = "Dungeon|Interior")
	TObjectPtr<UBoxComponent> InteriorBounds;

	/** Interior exposure clamp / AO from the tileset's InteriorLighting, applied inside InteriorBounds. */
	UPROPERTY(VisibleAnywhere, Category = "Dungeon|Interior")
	TObjectPtr<UPostProcessComponent> InteriorPostProcess;

	/** Size the box to the grid and push the tileset's interior settings (after a build); disable when cleared. */
	void ApplyInteriorPostProcess(bool bEnable);

	/** Doors then torches spawned by SpawnInteractables (authority, game worlds only). */
	UPROPERTY(Transient)
	TArray<TObjectPtr<AActor>> Interactables;

	/** Spawn one actor of Class at Transform, run its IDungeonInteractable setup, broadcast. */
	AActor* SpawnInteractable(TSubclassOf<AActor> Class, const FTransform& Transform, const FDungeonOpening* Opening, const FDungeonFixture* Fixture);

	bool bHasDungeon = false;

#if WITH_EDITOR
	void DrawDebugVisualization();
	void UpdateTickState();
	FColor GetRoomTypeColor(EDungeonRoomType Type) const;
	FString GetRoomTypeName(EDungeonRoomType Type) const;
#endif
};
