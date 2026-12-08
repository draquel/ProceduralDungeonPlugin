#include "DungeonEntranceStitcher.h"
#include "DungeonEntrancePassagePlan.h"
#include "DungeonVoxelConfig.h"
#include "DungeonVoxelLattice.h"
#include "DungeonVoxelIntegrationModule.h"
#include "DungeonTypes.h"
#include "DungeonBoundaryRules.h"
#include "VoxelData.h"
#include "VoxelEditManager.h"
#include "VoxelChunkManager.h"
#include "IVoxelWorldMode.h"
#include "VoxelWorldConfiguration.h"
#include "VoxelCoordinates.h"
#include "HAL/IConsoleManager.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

// The entrance stitch's writes (G302).
static TAutoConsoleVariable<int32> CVarDungeonStitchChunkWrite(
	TEXT("Dungeon.Stitch.ChunkWrite"), 1,
	TEXT("A/B (G302): 1, the default, writes a dungeon entrance's voxels chunk by chunk, each chunk in one call to the edit ")
	TEXT("manager (ApplySetVoxelsInChunk), the chunks in the order the stitch first reaches them; 0 writes them one at a time ")
	TEXT("through ApplyEdit in the stitch's order, as before. The same voxels, edit layers and edits file either way. Read at ")
	TEXT("each stitch."),
	ECVF_Default);

namespace
{
	/**
	 * 2-voxel shell: a single-voxel skin meshes as a pinched thin feature in smooth (MC/DC)
	 * worlds wherever the passage crosses open cave space — unstable normals streak the
	 * triplanar texturing. Two voxels give the mesher a solid interior sample so both faces
	 * mesh cleanly (and the shell survives a grazing edit).
	 */
	constexpr float JacketVoxels = 2.0f;

	/**
	 * Shell voxels are only written this many voxels or more below the LOCAL terrain surface.
	 * The top layers are solid ground already; painting them with the wall material only
	 * re-textures the surface (a stone ring around a shaft, a wide stone apron over a ramp's
	 * overlapping columns near the mouth).
	 */
	constexpr float SurfaceSkinVoxels = 2.0f;

	/** True when a world position lies inside an open (traversable) cell of the dungeon grid. */
	bool IsInsideOpenDungeonCell(const FDungeonResult& Result, const FVector& WorldOffset, const FVector& WorldPos)
	{
		const float CS = Result.CellWorldSize;
		const FIntVector Cell(
			FMath::FloorToInt32((WorldPos.X - WorldOffset.X) / CS),
			FMath::FloorToInt32((WorldPos.Y - WorldOffset.Y) / CS),
			FMath::FloorToInt32((WorldPos.Z - WorldOffset.Z) / CS));
		return Result.Grid.IsInBounds(Cell)
			&& FDungeonBoundaryRules::IsOpenCell(Result.Grid.GetCell(Cell).CellType);
	}
}

// ============================================================================
// Surface Detection
// ============================================================================

float UDungeonEntranceStitcher::DetectSurfaceHeight(UVoxelChunkManager* ChunkManager, const FDungeonVoxelLattice& Lattice, float X, float Y) const
{
	const IVoxelWorldMode* WorldMode = ChunkManager->GetWorldMode();
	if (!WorldMode)
	{
		return 0.0f;
	}
	// The world frame on a heightmap world: GetGeneratedSurfacePoint is the canonical analytic surface, continentalness
	// AND terrain-conditioning zones included, so the shaft top lands on the REAL generated surface. (The raw
	// IVoxelWorldMode::GetTerrainHeightAt misses conditioning: on a flattened POI pad it either capped the shaft below the
	// pad crust or collared it above.)
	if (!Lattice.bRotated && WorldMode->IsHeightmapBased())
	{
		return ChunkManager->GetGeneratedSurfacePoint(FVector(X, Y, 0.0)).Z;
	}
	// Any other frame (a planet POI's pad space, or the world frame off a heightmap): the frame-space height where the
	// frame's vertical line through (X, Y) meets the generated surface (conditioning included, as GetGeneratedSurfacePoint
	// on a heightmap): the root of f(z) = altitude(P(z)) - the generated surface's altitude along P(z)'s up line. df/dz is the
	// cosine between the frame's z and local up, within a few degrees of 1 across a dungeon, so a few corrected steps
	// converge to a hundredth of a unit.
	const FVector FrameUp = Lattice.Frame.GetUnitAxis(EAxis::Z);
	double Z = 0.0;
	for (int32 Step = 0; Step < 8; ++Step)
	{
		const FVector P = Lattice.Frame.TransformPositionNoScale(FVector(X, Y, Z));
		const double F = WorldMode->GetAltitude(P) - WorldMode->GetAltitude(ChunkManager->GetGeneratedSurfacePoint(P));
		if (FMath::Abs(F) < 0.01)
		{
			break;
		}
		Z -= F / FMath::Max(0.5, FVector::DotProduct(FrameUp, WorldMode->GetUpVector(P)));
	}
	return static_cast<float>(Z);
}

// ============================================================================
// Two-pass column carve
// ============================================================================

void UDungeonEntranceStitcher::CollectColumnInterior(
	const FDungeonVoxelLattice& Lattice,
	const FDungeonPassageSegment& Segment,
	TSet<FIntVector>& OutInterior)
{
	// Resolve on the voxel lattice, not by float-stepping from the column centre: the passage
	// origin has an arbitrary phase against the voxel grid, so stepping by VoxelSize skips voxels
	// and double-writes others, leaving an uncarved rind down the wall.
	const FVector& C = Segment.Center;
	const float H = Segment.HalfExtentXY;

	// The column is in the dungeon's frame (the world for an unrotated dungeon).
	Lattice.ForEachSampleInBox(
		FVector(C.X - H, C.Y - H, Segment.BottomZ),
		FVector(C.X + H, C.Y + H, Segment.TopZ),
		[&](const FIntVector& Index)
		{
			const FVector FramePos = Lattice.FramePosition(Index); // where this voxel is generated / meshed
			if (FMath::Abs(FramePos.X - C.X) < H && FMath::Abs(FramePos.Y - C.Y) < H)
			{
				OutInterior.Add(Index);
			}
		});
}

int32 UDungeonEntranceStitcher::PlaceColumnJacket(
	TFunctionRef<void(const FIntVector& Index, const FVoxelData& Voxel)> Write,
	const FDungeonVoxelLattice& Lattice,
	const FDungeonPassageSegment& Segment,
	const TSet<FIntVector>& Interior,
	const FDungeonResult& Result,
	const FVector& WorldOffset,
	float VoxelSize,
	TFunctionRef<float(float, float)> SampleSurfaceZ,
	TMap<FIntPoint, float>& SurfaceCache,
	uint8 WallMaterialID,
	uint8 BiomeID)
{
	if (!Segment.bWalls)
	{
		return 0;
	}

	const FVoxelData WallVoxel = FVoxelData::Solid(WallMaterialID, BiomeID);
	const float Thickness = JacketVoxels * VoxelSize;
	const float SurfaceSkin = SurfaceSkinVoxels * VoxelSize;
	const FVector& C = Segment.Center;
	const float Outer = Segment.HalfExtentXY + Thickness;
	const float ZPad = Segment.bFloorCeilingJacket ? Thickness : 0.0f;

	int32 Written = 0;
	Lattice.ForEachSampleInBox(
		FVector(C.X - Outer, C.Y - Outer, Segment.BottomZ - ZPad),
		FVector(C.X + Outer, C.Y + Outer, Segment.TopZ + ZPad),
		[&](const FIntVector& Index)
		{
			if (Interior.Contains(Index))
			{
				return; // passage interior (this or an overlapping column): never re-solidified
			}
			// In the dungeon's frame (the world for an unrotated dungeon).
			const FVector FramePos = Lattice.FramePosition(Index);

			// The carve may overshoot the terrain surface (breaking the mouth open), but the
			// shell must not follow it up: solid voxels placed in the air above the surface
			// would build a knee-high collar the character cannot step over. Nor into the
			// top layers just below it: they are solid ground already, and writing the wall
			// material there only re-textures the surface (the stone apron). The surface is
			// LOCAL — the ramp runs under terrain of varying height. (A rotated frame keys the
			// cache by the frame-space column a voxel wide.)
			float LocalSurfaceZ;
			{
				const FIntPoint ColumnKey = Lattice.bRotated
					? FIntPoint(FMath::FloorToInt32(FramePos.X / VoxelSize), FMath::FloorToInt32(FramePos.Y / VoxelSize))
					: FIntPoint(Index.X, Index.Y);
				if (const float* Cached = SurfaceCache.Find(ColumnKey))
				{
					LocalSurfaceZ = *Cached;
				}
				else
				{
					LocalSurfaceZ = SampleSurfaceZ(FramePos.X, FramePos.Y);
					SurfaceCache.Add(ColumnKey, LocalSurfaceZ);
				}
			}
			if (FramePos.Z >= LocalSurfaceZ - SurfaceSkin)
			{
				return;
			}
			// Never wall off the dungeon itself (the room face the corridor enters, the room
			// below a lid): its voids are the stamper's, and tile-dressed rooms are air.
			if (IsInsideOpenDungeonCell(Result, WorldOffset, FramePos))
			{
				return;
			}

			const float DX = FMath::Abs(FramePos.X - C.X);
			const float DY = FMath::Abs(FramePos.Y - C.Y);
			const bool bWithinOuterXY = DX < Outer && DY < Outer;
			const bool bWithinInnerXY = DX < Segment.HalfExtentXY && DY < Segment.HalfExtentXY;
			const bool bWithinZ = FramePos.Z >= Segment.BottomZ && FramePos.Z < Segment.TopZ;
			const bool bSideJacket = bWithinOuterXY && !bWithinInnerXY && bWithinZ;
			const bool bCapJacket = Segment.bFloorCeilingJacket && bWithinOuterXY && !bWithinZ;
			if (!bSideJacket && !bCapJacket)
			{
				return;
			}

			Write(Index, WallVoxel);
			++Written;
		});
	return Written;
}

// ============================================================================
// Cave opening carver
// ============================================================================

int32 UDungeonEntranceStitcher::CarveCaveOpening(
	TFunctionRef<void(const FIntVector& Index, const FVoxelData& Voxel)> Write,
	const FDungeonVoxelLattice& Lattice,
	const FDungeonPassageSegment& Segment,
	float SurfaceZ,
	float VoxelSize,
	const UDungeonVoxelConfig* Config)
{
	const FVector& EntranceCenter = Segment.Center;
	const float EntranceZ = Segment.BottomZ;
	const float CarveTopZ = Segment.TopZ;
	const float BaseRadius = Segment.HalfExtentXY;

	int32 VoxelsModified = 0;
	const FVoxelData AirVoxel = FVoxelData::Air();
	const FVoxelData WallVoxel = FVoxelData::Solid(Config->WallMaterialID, Config->DungeonBiomeID);

	// Carve a column with noise-displaced radius per Z-level; 2-voxel shell (see JacketVoxels).
	const float WallThickness = JacketVoxels * VoxelSize;
	const float TotalHeight = CarveTopZ - EntranceZ;

	// Widest the displaced column can ever get, so one lattice range covers every Z slice.
	const float MaxOuterRadius = BaseRadius * 1.3f + WallThickness + VoxelSize * 1.5f;

	// Per sample, in the dungeon's frame (the world for an unrotated dungeon): the displacement and taper follow the
	// sample's own height, which for an unrotated dungeon is its lattice plane's Z.
	Lattice.ForEachSampleInBox(
		FVector(EntranceCenter.X - MaxOuterRadius, EntranceCenter.Y - MaxOuterRadius, EntranceZ),
		FVector(EntranceCenter.X + MaxOuterRadius, EntranceCenter.Y + MaxOuterRadius, CarveTopZ),
		[&](const FIntVector& Index)
		{
			const FVector FramePos = Lattice.FramePosition(Index); // where this voxel is generated / meshed
			const double Z = FramePos.Z;
			const float ZNormalized = static_cast<float>((Z - EntranceZ) / FMath::Max(TotalHeight, 1.0f));
			const float NoiseX = FMath::Sin(Z * 0.03f) * VoxelSize * 1.5f;
			const float NoiseY = FMath::Cos(Z * 0.037f) * VoxelSize * 1.5f;
			// Radius tapers: wider at top (cave mouth), narrower at bottom
			const float RadiusFactor = FMath::Lerp(0.7f, 1.3f, ZNormalized);
			const float Radius = BaseRadius * RadiusFactor;
			const float OuterRadius = Radius + WallThickness;

			const float CenterX = EntranceCenter.X + NoiseX;
			const float CenterY = EntranceCenter.Y + NoiseY;

			const float DistXY = FMath::Sqrt(
				FMath::Square(FramePos.X - CenterX) + FMath::Square(FramePos.Y - CenterY));

			if (DistXY < Radius)
			{
				Write(Index, AirVoxel);
				++VoxelsModified;
			}
			else if (DistXY < OuterRadius && FramePos.Z < SurfaceZ) // no wall collar above ground
			{
				Write(Index, WallVoxel);
				++VoxelsModified;
			}
		});

	return VoxelsModified;
}

// ============================================================================
// Main Entry Point
// ============================================================================

int32 UDungeonEntranceStitcher::StitchEntranceInFrame(
	const FDungeonResult& Result,
	UVoxelChunkManager* ChunkManager,
	const FVector& WorldOffset,
	EDungeonEntranceStyle Style,
	UDungeonVoxelConfig* Config,
	bool bStopAtEntranceCellTop,
	float SideTunnelFloorLift,
	const FTransform& Frame)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_StitchEntrance);
	FDungeonEntranceStitchPlan Plan;
	if (!PlanEntranceInFrame(Result, ChunkManager, WorldOffset, Style, Config, bStopAtEntranceCellTop, SideTunnelFloorLift, Frame, Plan))
	{
		return -1;
	}
	return ApplyEntrancePlan(ChunkManager, Plan);
}

bool UDungeonEntranceStitcher::PlanEntranceInFrame(
	const FDungeonResult& Result,
	UVoxelChunkManager* ChunkManager,
	const FVector& WorldOffset,
	EDungeonEntranceStyle Style,
	UDungeonVoxelConfig* Config,
	bool bStopAtEntranceCellTop,
	float SideTunnelFloorLift,
	const FTransform& Frame,
	FDungeonEntranceStitchPlan& OutPlan) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_Plan);
	OutPlan = FDungeonEntranceStitchPlan();
	if (!ChunkManager)
	{
		UE_LOG(LogDungeonVoxelIntegration, Error, TEXT("StitchEntrance: ChunkManager is null"));
		return false;
	}

	if (!Config)
	{
		UE_LOG(LogDungeonVoxelIntegration, Error, TEXT("StitchEntrance: Config is null"));
		return false;
	}

	if (Result.EntranceRoomIndex < 0)
	{
		UE_LOG(LogDungeonVoxelIntegration, Error, TEXT("StitchEntrance: No entrance defined in dungeon result"));
		return false;
	}

	const UVoxelWorldConfiguration* VoxelConfig = ChunkManager->GetConfiguration();
	if (!VoxelConfig)
	{
		UE_LOG(LogDungeonVoxelIntegration, Error, TEXT("StitchEntrance: VoxelWorldConfiguration is null"));
		return false;
	}
	if (!ChunkManager->GetEditManager())
	{
		UE_LOG(LogDungeonVoxelIntegration, Error, TEXT("StitchEntrance: EditManager is null"));
		return false;
	}

	const float VoxelSize = VoxelConfig->VoxelSize;

	// The dungeon's frame (identity: the world). Positions below are in it; the surface is its height along the frame's z.
	FDungeonVoxelLattice Lattice(VoxelConfig->WorldOrigin, VoxelSize);
	Lattice.SetFrame(Frame);
	auto SampleSurface = [this, ChunkManager, &Lattice](float X, float Y)
	{
		return DetectSurfaceHeight(ChunkManager, Lattice, X, Y);
	};

	// The geometry is decided from the dungeon's recorded approach, so the carve stays inside the
	// volume the generator kept clear. A mismatched style is refused rather than carved blindly.
	const FDungeonEntrancePassagePlan Plan = FDungeonEntrancePassagePlan::Build(
		Result, WorldOffset, Style, VoxelSize, bStopAtEntranceCellTop, SideTunnelFloorLift, SampleSurface);

	if (!Plan.IsValid())
	{
		UE_LOG(LogDungeonVoxelIntegration, Error, TEXT("StitchEntrance: refused — %s"), *Plan.Error);
		return false;
	}
	if (!Plan.Note.IsEmpty())
	{
		UE_LOG(LogDungeonVoxelIntegration, Warning, TEXT("StitchEntrance: %s"), *Plan.Note);
	}

	UE_LOG(LogDungeonVoxelIntegration, Log,
		TEXT("StitchEntrance: Style=%d Approach=%d EntranceCell=(%d,%d,%d) StopAtTop=%d segments=%d surface=%.0f carveTop=%.0f entranceZ=%.0f"),
		static_cast<int32>(Style), static_cast<int32>(Plan.Approach),
		Result.EntranceCell.X, Result.EntranceCell.Y, Result.EntranceCell.Z,
		bStopAtEntranceCellTop ? 1 : 0, Plan.Segments.Num(), Plan.SurfaceZ, Plan.CarveTopZ, Plan.EntranceZ);

	static const TCHAR* OpNames[] = { TEXT("Entrance Shaft"), TEXT("Entrance Sloped Tunnel"), TEXT("Entrance Cave Opening"), TEXT("Entrance Trapdoor") };
	const int32 StyleIdx = FMath::Clamp(static_cast<int32>(Style), 0, 3);

	OutPlan.Lattice = Lattice;
	OutPlan.Layout.WorldOrigin = VoxelConfig->WorldOrigin;
	OutPlan.Layout.VoxelSize = VoxelSize;
	OutPlan.Layout.ChunkSize = VoxelConfig->ChunkSize;
	OutPlan.OperationName = OpNames[StyleIdx];
	OutPlan.Segments = Plan.Segments.Num();

	// Every write in the passes' order (what ApplyEdit was given one at a time before G302).
	TArray<FDungeonStampWrite>& Writes = OutPlan.Writes;
	auto Write = [&Writes](const FIntVector& Index, const FVoxelData& Voxel)
	{
		FDungeonStampWrite& Entry = Writes.AddDefaulted_GetRef();
		Entry.Index = Index;
		Entry.PackedVoxel = Voxel.Pack();
	};

	if (Style == EDungeonEntranceStyle::CaveOpening && Plan.Segments.Num() > 0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_CaveOpening);
		CarveCaveOpening(Write, Lattice, Plan.Segments[0], Plan.SurfaceZ, VoxelSize, Config);
	}
	else
	{
		// Pass 1: the union of every column's interior, then air.
		TSet<FIntVector> Interior;
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_Interior);
			for (const FDungeonPassageSegment& Seg : Plan.Segments)
			{
				CollectColumnInterior(Lattice, Seg, Interior);
			}
			const FVoxelData AirVoxel = FVoxelData::Air();
			Writes.Reserve(Interior.Num() * 2);
			for (const FIntVector& Index : Interior)
			{
				Write(Index, AirVoxel);
			}
		}

		// Pass 2: shells, never over an interior sample, an open dungeon cell, or the natural
		// surface skin. The local surface is sampled once per lattice column across all segments.
		TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_Shells);
		TMap<FIntPoint, float> SurfaceCache;
		for (const FDungeonPassageSegment& Seg : Plan.Segments)
		{
			PlaceColumnJacket(Write, Lattice, Seg, Interior, Result, WorldOffset,
				VoxelSize, SampleSurface, SurfaceCache, Config->WallMaterialID, Config->DungeonBiomeID);
		}
	}

	// By chunk: the chunk the edit manager resolves each write's edit position to (ApplyEdit's own conversion), the chunks
	// in the order the writes first reach them and in each its writes in their order. A voxel is in one chunk only, so a
	// chunk's writes keep their order among themselves and every voxel's last write is the same as one at a time; a layer
	// is made at its chunk's first write either way, so the layers' map (the edits file's order) is the same too.
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_ByChunk);
		TMap<FIntVector, int32> ChunkSlot;
		for (const FDungeonStampWrite& Entry : Writes)
		{
			const FIntVector Chunk = FVoxelCoordinates::WorldToChunk(
				Lattice.EditPosition(Entry.Index) - OutPlan.Layout.WorldOrigin, OutPlan.Layout.ChunkSize, OutPlan.Layout.VoxelSize);
			int32* Slot = ChunkSlot.Find(Chunk);
			if (!Slot)
			{
				Slot = &ChunkSlot.Add(Chunk, OutPlan.Chunks.Num());
				OutPlan.Chunks.AddDefaulted_GetRef().ChunkCoord = Chunk;
			}
			OutPlan.Chunks[*Slot].Writes.Add(Entry);
		}
	}

	// The chunks marked dirty after the operation: every segment, every chunk-height slice of it.
	const float ChunkStride = VoxelSize * 32.0f;
	for (const FDungeonPassageSegment& Seg : Plan.Segments)
	{
		for (float Z = Seg.BottomZ; Z < Seg.TopZ + ChunkStride; Z += ChunkStride)
		{
			OutPlan.DirtyChunks.Add(
				ChunkManager->WorldToChunkCoord(Lattice.ToWorld(FVector(Seg.Center.X, Seg.Center.Y, FMath::Min(Z, Seg.TopZ)))));
		}
	}

	OutPlan.bValid = true;
	return true;
}

int32 UDungeonEntranceStitcher::ApplyEntrancePlan(UVoxelChunkManager* ChunkManager, const FDungeonEntranceStitchPlan& Plan)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_Apply);
	UVoxelEditManager* EditManager = ChunkManager ? ChunkManager->GetEditManager() : nullptr;
	if (!Plan.bValid || !EditManager)
	{
		return -1;
	}

	// Outside the undo history, as the dungeon stamp (world modes review G68).
	EditManager->BeginEditOperation(Plan.OperationName, /*bAddToUndoHistory=*/false);
	EditManager->SetEditSource(EEditSource::System);

	int32 VoxelsModified = 0;
	if (CVarDungeonStitchChunkWrite.GetValueOnGameThread() != 0)
	{
		// Each chunk in one call (G302, as the planned stamp's chunks, G291): the voxels by their place in the chunk (a
		// lattice index less the chunk's first). No change record where nothing reads it: the operation is outside the
		// history, and the edit manager keeps the record of one that is not Local (its replicated change is sent from it).
		const int32 ChunkSize = Plan.Layout.ChunkSize;
		TArray<FVoxelChunkSetVoxel> Voxels;
		for (const FDungeonStampChunkWrites& Chunk : Plan.Chunks)
		{
			const FIntVector First = Chunk.ChunkCoord * ChunkSize;
			Voxels.Reset(Chunk.Writes.Num());
			for (const FDungeonStampWrite& Entry : Chunk.Writes)
			{
				FVoxelChunkSetVoxel& Voxel = Voxels.AddDefaulted_GetRef();
				Voxel.LocalPosition = Entry.Index - First;
				Voxel.Voxel = FVoxelData::Unpack(Entry.PackedVoxel);
			}
			VoxelsModified += EditManager->ApplySetVoxelsInChunk(Chunk.ChunkCoord, Voxels, /*bKeepChangeRecord=*/false);
		}
	}
	else
	{
		// One at a time in the passes' order, as before G302.
		for (const FDungeonStampWrite& Entry : Plan.Writes)
		{
			if (EditManager->ApplyEdit(Plan.Lattice.EditPosition(Entry.Index), FVoxelData::Unpack(Entry.PackedVoxel), EEditMode::Set))
			{
				++VoxelsModified;
			}
		}
	}

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(DungeonStitch_EndOperation);
		EditManager->EndEditOperation();
	}

	// Mark affected chunks dirty: every segment, every chunk-height slice of it.
	for (const FIntVector& ChunkCoord : Plan.DirtyChunks)
	{
		ChunkManager->MarkChunkDirty(ChunkCoord);
	}

	UE_LOG(LogDungeonVoxelIntegration, Log,
		TEXT("StitchEntrance: %s carved %d segment(s), %d voxels modified"),
		*Plan.OperationName, Plan.Segments, VoxelsModified);

	return VoxelsModified;
}
