#pragma once

#include "CoreMinimal.h"
#include "DungeonVoxelTypes.h"
#include "DungeonVoxelLattice.h"
#include "DungeonVoxelStamper.h"
#include "DungeonEntranceStitcher.generated.h"

struct FDungeonResult;
struct FDungeonPassageSegment;
struct FDungeonEntrancePassagePlan;
class UVoxelChunkManager;
class UDungeonVoxelConfig;
struct FVoxelData;

/**
 * An entrance stitch worked out and not yet written (UDungeonEntranceStitcher::PlanEntranceInFrame, G302): every write the
 * stitch makes, in the order its passes make them, and the same writes by chunk. Planning reads the generated surface
 * only (no voxel, no edit), so a plan made a tick before it is applied writes what the stitch would have written then.
 */
struct DUNGEONVOXELINTEGRATION_API FDungeonEntranceStitchPlan
{
	/** The world's lattice in the dungeon's frame (the writes' edit positions). */
	FDungeonVoxelLattice Lattice;

	/** The voxel world's layout the plan was made for. */
	FDungeonStampWorldLayout Layout;

	/** The edit operation's name (the style's: "Entrance Shaft", ...). */
	FString OperationName;

	/** Every write in the order the passes make it; a voxel written twice (two columns' shells) is here twice. */
	TArray<FDungeonStampWrite> Writes;

	/**
	 * The same writes by the chunk the edit manager resolves each one's edit position to: the chunks in the order the
	 * writes first reach them, and in each its writes in their order. Written chunk by chunk in that order, the edit layers
	 * end as the writes one at a time leave them, their maps' order included (a layer is made at its chunk's first write).
	 */
	TArray<FDungeonStampChunkWrites> Chunks;

	/** The chunks the stitch marks dirty after its operation: every segment's chunk-height slices. */
	TArray<FIntVector> DirtyChunks;

	/** The passage's segments (the log's count). */
	int32 Segments = 0;

	/** Whether the plan was made (false: refused or failed, the log says why). */
	bool bValid = false;
};

/**
 * Connects the dungeon entrance to the terrain surface.
 *
 * Carves a traversable passage between the voxel terrain surface and the dungeon entrance using
 * one of four visual styles. The geometry comes from FDungeonEntrancePassagePlan, which reads
 * FDungeonResult::EntranceApproach so the carve stays inside the volume the generator kept
 * clear; a style that does not match the dungeon's approach is refused. Works with the
 * VoxelEditManager to create undo-able edits marked as System source.
 *
 * The carve is two-pass: every segment's interior is collected and set to air first, then the
 * shells are placed only on samples that are neither passage interior nor inside an open dungeon
 * cell. Segments overlap (a ramp is a stack of columns a voxel apart), so a one-pass carve let
 * each column's shell re-solidify its neighbour's interior.
 */
UCLASS(BlueprintType)
class DUNGEONVOXELINTEGRATION_API UDungeonEntranceStitcher : public UObject
{
	GENERATED_BODY()

public:

	/**
	 * Stitch a passage from the terrain surface to the dungeon entrance, the dungeon laid out in a frame (spherical Phase 5,
	 * SP-G6): WorldOffset and the passage plan are in frame space, mapped to the world by Frame (the identity on a heightmap
	 * world; a planet POI's pad space), and the terrain surface is the frame-space height where the frame's vertical line
	 * meets the generated surface (DetectSurfaceHeight). The one entry point (code review CR2, DNG-11).
	 * @param Result The generated dungeon data (EntranceCell, EntranceApproach, CellWorldSize).
	 * @param ChunkManager The voxel chunk manager to edit.
	 * @param WorldOffset Offset applied to dungeon grid coordinates (frame space).
	 * @param Style Visual style for the entrance passage. Must agree with the dungeon's approach:
	 *        VerticalShaft / CaveOpening / Trapdoor need FromAbove, SlopedTunnel needs FromSide;
	 *        a result with approach None accepts any style best-effort.
	 * @param Config Material and scale configuration.
	 * @param bStopAtEntranceCellTop Stop a vertical carve at the entrance ROOM's lid (the top plane
	 *        of FDungeonResult::GetEntranceOpeningCell) instead of the entrance cell's bottom, and
	 *        a side tunnel at the room face instead of carving the opening cell. For tile-dressed
	 *        dungeons (CarveOnly + ADungeonActor): the mapper opens that lid / wall, and carving
	 *        deeper would run the passage (and its wall shell) through the tiled room interior.
	 * @param SideTunnelFloorLift SlopedTunnel only: raise the tunnel floor this much above the
	 *        entrance cell's bottom so it meets the room's walkable floor (tile slab or stone
	 *        lining thickness) instead of stepping up into it.
	 * @param Frame Frame space to world (FTransform::Identity: the world).
	 * @return Number of voxels modified, or -1 on failure (including a style / approach mismatch).
	 */
	UFUNCTION(BlueprintCallable, Category = "Dungeon|Voxel|Entrance")
	int32 StitchEntranceInFrame(
		const FDungeonResult& Result,
		UVoxelChunkManager* ChunkManager,
		const FVector& WorldOffset,
		EDungeonEntranceStyle Style,
		UDungeonVoxelConfig* Config,
		bool bStopAtEntranceCellTop,
		float SideTunnelFloorLift,
		const FTransform& Frame);

	/**
	 * Work out StitchEntranceInFrame's writes without making them (G302), game thread: the passage plan and both passes
	 * (or the cave opening), reading the generated surface only. ApplyEntrancePlan then writes them.
	 * @param Result, ChunkManager, WorldOffset, Style, Config, bStopAtEntranceCellTop, SideTunnelFloorLift, Frame As
	 *        StitchEntranceInFrame's
	 * @param OutPlan Receives the plan
	 * @return Whether the plan was made (false on the failures StitchEntranceInFrame returns -1 for)
	 */
	bool PlanEntranceInFrame(
		const FDungeonResult& Result,
		UVoxelChunkManager* ChunkManager,
		const FVector& WorldOffset,
		EDungeonEntranceStyle Style,
		UDungeonVoxelConfig* Config,
		bool bStopAtEntranceCellTop,
		float SideTunnelFloorLift,
		const FTransform& Frame,
		FDungeonEntranceStitchPlan& OutPlan) const;

	/**
	 * Write a planned stitch, game thread: one edit operation outside the undo history with the System source (left set),
	 * then its chunks marked dirty. With Dungeon.Stitch.ChunkWrite 1 (the default) each chunk goes to the edit manager in
	 * one call (UVoxelEditManager::ApplySetVoxelsInChunk, no change record where nothing reads it), in the plan's chunk
	 * order; 0 writes the voxels one at a time through ApplyEdit in the passes' order, as before. The same voxels, the same
	 * edit layers and the same edits file either way.
	 * @param ChunkManager The voxel world
	 * @param Plan         The plan (PlanEntranceInFrame)
	 * @return The voxels written (a voxel written twice counted twice), or -1 for an invalid plan
	 */
	static int32 ApplyEntrancePlan(UVoxelChunkManager* ChunkManager, const FDungeonEntranceStitchPlan& Plan);

private:
	/**
	 * The frame-space height of the generated terrain surface on the lattice frame's vertical line through (X, Y): on a
	 * heightmap world in the world frame UVoxelChunkManager::GetGeneratedSurfacePoint (the analytic surface, continentalness
	 * and conditioning included); in any other frame where the line's altitude equals the generated surface's along local up
	 * there (GetGeneratedSurfacePoint, conditioning included). One sampler for every world (code review CR2, DNG-12).
	 */
	float DetectSurfaceHeight(UVoxelChunkManager* ChunkManager, const struct FDungeonVoxelLattice& Lattice, float X, float Y) const;

	/** Pass 1: add every lattice sample inside the column to OutInterior. */
	static void CollectColumnInterior(
		const FDungeonVoxelLattice& Lattice,
		const FDungeonPassageSegment& Segment,
		TSet<FIntVector>& OutInterior);

	/**
	 * Pass 2: place the column's shell (sides, plus floor and ceiling when the segment asks) on
	 * every sample of the widened box that is not passage interior, not inside an open dungeon
	 * cell, and at least SurfaceSkinVoxels below the LOCAL terrain surface. A shell above the
	 * surface would collar the mouth; a shell in the top voxel layers re-textures ground that
	 * is solid anyway to dungeon stone (the ramp's overlapping columns painted a wide stone
	 * apron around the mouth), so those layers keep their natural material.
	 * @param SampleSurfaceZ Terrain surface height at a world XY (cached per lattice column).
	 * @param SurfaceCache   Per-(IX,IY) surface heights, shared across the segments of one carve.
	 * @param Write          Takes each shell voxel (its lattice index and value), in order.
	 * @return Voxels written.
	 */
	static int32 PlaceColumnJacket(
		TFunctionRef<void(const FIntVector& Index, const FVoxelData& Voxel)> Write,
		const FDungeonVoxelLattice& Lattice,
		const FDungeonPassageSegment& Segment,
		const TSet<FIntVector>& Interior,
		const FDungeonResult& Result,
		const FVector& WorldOffset,
		float VoxelSize,
		TFunctionRef<float(float WorldX, float WorldY)> SampleSurfaceZ,
		TMap<FIntPoint, float>& SurfaceCache,
		uint8 WallMaterialID,
		uint8 BiomeID);

	/**
	 * The CaveOpening style: a noise-displaced, tapering column around the plan's single segment.
	 * @param Write Takes each voxel (its lattice index and value), in order
	 * @return Voxels written
	 */
	static int32 CarveCaveOpening(
		TFunctionRef<void(const FIntVector& Index, const FVoxelData& Voxel)> Write,
		const FDungeonVoxelLattice& Lattice,
		const FDungeonPassageSegment& Segment,
		float SurfaceZ,
		float VoxelSize,
		const UDungeonVoxelConfig* Config);
};
