// Test_DungeonStitchChunkWrite.cpp — an entrance stitch written chunk by chunk is the stitch written a voxel at a time (G302).
//
// The entrance stitch went through UVoxelEditManager::ApplyEdit a voxel at a time, 2 to 4.5 ms of the dungeon stamp's last
// tick on VoxelDemo. UDungeonEntranceStitcher now works its writes out first (PlanEntranceInFrame) and writes them by chunk
// (ApplyEntrancePlan: UVoxelEditManager::ApplySetVoxelsInChunk, the chunks in the order the writes first reach them, each
// chunk's writes in their order); Dungeon.Stitch.ChunkWrite 0 writes them one at a time in the passes' order, as before.
//
// - Dungeon.Stitch.ChunkWrite: on a plane and a small planet (the dungeon in a tangent frame), for a vertical shaft, a
//   cave opening and a sloped tunnel, the same dungeon stamped and then stitched in two worlds, one on each path, as the POI
//   bridge does it (Local, System, outside the history), with a player's replicated dig at the mouth before the stitch
//   (its voxels marked: the stitch's Local writes leave them) and a player's replicated fill in the shaft after it (it
//   wins over the stitch). Both worlds end with the same edits file byte for byte (the chunks and every chunk's edits in
//   their order, the marked voxels), the same OnChunkEdited broadcasts during the stitch, the same voxel count; no undo
//   step and the System source left. The stitch's writes go back and forth between chunks (non-vacuous: the order of
//   the writes one at a time is not the order by chunk).

#include "Misc/AutomationTest.h"
#include "DungeonVoxelTestFixtures.h"
#include "DungeonConfiguration.h"
#include "DungeonEntrancePassagePlan.h"
#include "DungeonEntranceStitcher.h"
#include "DungeonGenerator.h"
#include "DungeonTypes.h"
#include "DungeonVoxelConfig.h"
#include "DungeonVoxelStamper.h"
#include "HAL/FileManager.h"
#include "IVoxelWorldMode.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "VoxelChunkManager.h"
#include "VoxelCoordinates.h"
#include "VoxelEditManager.h"
#include "VoxelEditTypes.h"
#include "VoxelWorldConfiguration.h"
#include "Testing/VoxelTestChunkWorld.h"
#include "Testing/VoxelTestScopedCVar.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace DungeonStitchChunkWriteTest
{
	using namespace DungeonVoxelTesting;

	/** The tangent frame at a latitude and longitude of a planet centred at the origin: x east, y north, z local up. */
	FTransform TangentFrame(double LatDeg, double LonDeg, double Radius)
	{
		const double Lat = FMath::DegreesToRadians(LatDeg);
		const double Lon = FMath::DegreesToRadians(LonDeg);
		const FVector Up(FMath::Cos(Lat) * FMath::Cos(Lon), FMath::Cos(Lat) * FMath::Sin(Lon), FMath::Sin(Lat));
		const FVector East = FVector::CrossProduct(FVector::UpVector, Up).GetSafeNormal();
		const FVector North = FVector::CrossProduct(Up, East);
		return FTransform(East, North, Up, Up * Radius);
	}

	/** What one path's world ended with. */
	struct FOutcome
	{
		TArray<uint8> EditsFile;
		TArray<FString> Broadcasts;
		int32 Stitched = 0;
		int32 PlanChunks = 0;
		int32 ChunkSwitches = 0;
		int32 DugKept = 0;
		bool bFillWon = false;
		bool bUndo = false;
		EEditSource Source = EEditSource::Player;
		bool bRan = false;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDungeonStitchChunkWriteTest, "Dungeon.Stitch.ChunkWrite",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FDungeonStitchChunkWriteTest::RunTest(const FString& Parameters)
{
	using namespace DungeonStitchChunkWriteTest;
	UDungeonConfiguration* Config = MakeConfig();
	UDungeonVoxelConfig* VoxelConfig = MakeVoxelConfig(3);
	VoxelConfig->CarveMarginVoxels = 1.5f;
	const double Radius = 20000.0;

	for (const EDungeonEntranceStyle Style : { EDungeonEntranceStyle::VerticalShaft, EDungeonEntranceStyle::CaveOpening, EDungeonEntranceStyle::SlopedTunnel })
	{
		UDungeonGenerator* Generator = NewObject<UDungeonGenerator>();
		const FDungeonResult Result = Generator->GenerateWithEntrance(Config, 4242, FDungeonEntrancePassagePlan::MakeSpecForStyle(Style));
		const FString StyleName = Style == EDungeonEntranceStyle::VerticalShaft ? TEXT("shaft")
			: (Style == EDungeonEntranceStyle::CaveOpening ? TEXT("cave opening") : TEXT("sloped tunnel"));
		if (!TestTrue(StyleName + TEXT(": the dungeon generates with its approach (non-vacuous)"),
			Result.Rooms.Num() > 0 && Result.EntranceRoomIndex >= 0 && Result.EntranceApproach.bSatisfied))
		{
			continue;
		}
		const float CS = Result.CellWorldSize;

		for (const bool bPlanet : { false, true })
		{
			const FString What = StyleName + (bPlanet ? TEXT(" on a planet") : TEXT(" on a plane"));
			const FTransform Frame = bPlanet ? TangentFrame(-35.0, 140.0, Radius) : FTransform::Identity;
			FOutcome Outcomes[2];
			for (const int32 Path : { 0, 1 })
			{
				VoxelTesting::FScopedCVar PathCVar(TEXT("Dungeon.Stitch.ChunkWrite"), Path);
				VoxelTesting::FTestChunkWorld W;
				W.Create(Path == 0 ? TEXT("DungeonStitchWriteA") : TEXT("DungeonStitchWriteB"));
				if (bPlanet)
				{
					W.ConfigureSmallPlanet(Radius);
				}
				else
				{
					W.ConfigureSmallPlane();
				}
				W.StartManager();
				UVoxelEditManager* Edits = W.Manager ? W.Manager->GetEditManager() : nullptr;
				const IVoxelWorldMode* WorldMode = W.Manager ? W.Manager->GetWorldMode() : nullptr;
				if (!TestTrue(What + TEXT(": the world"), Edits != nullptr && WorldMode != nullptr))
				{
					W.Stop();
					break;
				}
				// The entrance cell under the frame's origin, the grid's top 900 under the generated surface there.
				const FVector Datum = Frame.GetLocation();
				const double SurfaceZ = bPlanet
					? WorldMode->GetAltitude(W.Manager->GetGeneratedSurfacePoint(Datum))
					: W.Manager->GetGeneratedSurfacePoint(FVector::ZeroVector).Z;
				const FVector Offset(-(Result.EntranceCell.X + 0.5f) * CS, -(Result.EntranceCell.Y + 0.5f) * CS,
					SurfaceZ - 900.0 - Result.GridSize.Z * CS);

				// The bridge's edits: Local and System, outside the history.
				Edits->SetEditReplication(EVoxelEditReplication::Local);
				UDungeonVoxelStamper* Stamper = NewObject<UDungeonVoxelStamper>();
				const FDungeonStampResult Stamp = Stamper->StampDungeonInFrame(Result, W.Manager, Offset, EDungeonStampMode::CarveUnderground,
					VoxelConfig, Frame);

				// The stitch's plan, read for the test (the stitch below makes its own, the same).
				UDungeonEntranceStitcher* Stitcher = NewObject<UDungeonEntranceStitcher>();
				FDungeonEntranceStitchPlan Plan;
				Stitcher->PlanEntranceInFrame(Result, W.Manager, Offset, Style, VoxelConfig, /*bStopAtEntranceCellTop=*/false, 0.0f, Frame, Plan);
				FOutcome& Out = Outcomes[Path];
				Out.PlanChunks = Plan.Chunks.Num();
				FIntVector LastChunk(MAX_int32);
				for (const FDungeonStampWrite& Write : Plan.Writes)
				{
					const FIntVector Chunk = FVoxelCoordinates::WorldToChunk(Plan.Lattice.EditPosition(Write.Index) - Plan.Layout.WorldOrigin,
						Plan.Layout.ChunkSize, Plan.Layout.VoxelSize);
					Out.ChunkSwitches += Chunk != LastChunk ? 1 : 0;
					LastChunk = Chunk;
				}
				if (!TestTrue(What + TEXT(": the stamp and the stitch's plan"), Stamp.bSuccess && Plan.bValid && Plan.Writes.Num() > 100))
				{
					W.Stop();
					break;
				}

				// A player's replicated dig at the mouth before the stitch: its voxels are marked, and the stitch leaves them.
				const FVector Mouth = Plan.Lattice.EditPosition(Plan.Writes[Plan.Writes.Num() / 3].Index);
				Edits->SetEditSource(EEditSource::Player);
				Edits->SetEditReplication(EVoxelEditReplication::Replicated);
				FVoxelBrushParams Brush;
				Brush.Radius = W.Config->VoxelSize * 2.5f;
				Brush.DensityDelta = 200;
				Edits->ApplyBrushEdit(Mouth, Brush, EEditMode::Add);
				Edits->ClearHistory();
				Edits->SetEditReplication(EVoxelEditReplication::Local);

				Edits->OnChunkEdited.AddLambda([&Out, Edits](const FIntVector& Chunk, EEditSource Source, const FVector& Centre, float EditRadius)
				{
					FIntVector Min, Max;
					const bool bBounds = Edits->GetBroadcastEditBounds(Min, Max);
					Out.Broadcasts.Add(FString::Printf(TEXT("%s src=%d r=%.1f b=%d %s..%s"), *Chunk.ToString(), static_cast<int32>(Source), EditRadius,
						bBounds ? 1 : 0, *Min.ToString(), *Max.ToString()));
				});
				Out.Stitched = Stitcher->StitchEntranceInFrame(Result, W.Manager, Offset, Style, VoxelConfig, /*bStopAtEntranceCellTop=*/false, 0.0f, Frame);
				Edits->OnChunkEdited.Clear();
				Out.bUndo = Edits->CanUndo();
				Out.Source = Edits->GetEditSource();

				// The dig's voxels the stitch writes: left as the dig made them.
				for (const FDungeonStampChunkWrites& Chunk : Plan.Chunks)
				{
					const FChunkEditLayer* Layer = Edits->GetEditLayer(Chunk.ChunkCoord);
					const FIntVector First = Chunk.ChunkCoord * Plan.Layout.ChunkSize;
					for (const FDungeonStampWrite& Write : Chunk.Writes)
					{
						const FIntVector Local = Write.Index - First;
						const FVoxelEdit* Edit = Layer ? Layer->GetEdit(Local) : nullptr;
						Out.DugKept += Layer && Layer->IsReplicatedVoxel(Layer->ToIndex(Local))
							&& !(Edit && Edit->EditMode == EEditMode::Set && Edit->NewData.Pack() == Write.PackedVoxel) ? 1 : 0;
					}
				}

				// A player's replicated fill in the shaft after the stitch: it wins (the last edit of a voxel is its value).
				const FDungeonStampWrite& Filled = Plan.Writes[Plan.Writes.Num() / 5];
				const FVector FillAt = Plan.Lattice.EditPosition(Filled.Index);
				Edits->SetEditSource(EEditSource::Player);
				Edits->SetEditReplication(EVoxelEditReplication::Replicated);
				FVoxelData Rock = FVoxelData::Solid(7, 0);
				Edits->ApplyEdit(FillAt, Rock, EEditMode::Set);
				Edits->ClearHistory();
				{
					const FIntVector Chunk = FVoxelCoordinates::WorldToChunk(FillAt - Plan.Layout.WorldOrigin, Plan.Layout.ChunkSize, Plan.Layout.VoxelSize);
					const FChunkEditLayer* Layer = Edits->GetEditLayer(Chunk);
					const FVoxelEdit* Edit = Layer ? Layer->GetEdit(Filled.Index - Chunk * Plan.Layout.ChunkSize) : nullptr;
					Out.bFillWon = Edit && Edit->EditMode == EEditMode::Set && Edit->NewData.Pack() == Rock.Pack();
				}

				const FString File = FPaths::Combine(FPaths::AutomationTransientDir(), FString::Printf(TEXT("DungeonStitchWrite_%d.vedits"), Path));
				if (Edits->SaveEditsToFile(File))
				{
					FFileHelper::LoadFileToArray(Out.EditsFile, *File);
					IFileManager::Get().Delete(*File);
				}
				Out.bRan = true;
				W.Stop();
			}

			const FOutcome& A = Outcomes[0];
			const FOutcome& B = Outcomes[1];
			if (!TestTrue(What + TEXT(": both paths ran"), A.bRan && B.bRan))
			{
				continue;
			}
			AddInfo(FString::Printf(TEXT("%s: %d voxels stitched in %d chunks, the writes switching chunk %d times; %d left as the dig made them; %d broadcasts"),
				*What, B.Stitched, B.PlanChunks, B.ChunkSwitches, B.DugKept, B.Broadcasts.Num()));
			TestTrue(What + TEXT(": the stitch writes (non-vacuous)"), B.Stitched > 100);
			if (Style != EDungeonEntranceStyle::SlopedTunnel || B.PlanChunks > 1)
			{
				TestTrue(What + TEXT(": the writes one at a time go back and forth between chunks (non-vacuous)"), B.ChunkSwitches > B.PlanChunks);
			}
			TestTrue(What + TEXT(": the edits file is written (non-vacuous)"), B.EditsFile.Num() > 1000);
			TestTrue(What + TEXT(": the same edits file, byte for byte"), A.EditsFile == B.EditsFile);
			TestEqual(What + TEXT(": the same voxel count"), B.Stitched, A.Stitched);
			TestEqual(What + TEXT(": the same broadcasts"), FString::Join(B.Broadcasts, TEXT("\n")), FString::Join(A.Broadcasts, TEXT("\n")));
			TestTrue(What + TEXT(": the dig's voxels kept where the stitch met them (non-vacuous)"), B.DugKept > 0);
			TestEqual(What + TEXT(": ... the same on both paths"), B.DugKept, A.DugKept);
			TestTrue(What + TEXT(": a later player edit wins on both paths"), A.bFillWon && B.bFillWon);
			TestFalse(What + TEXT(": no undo step"), A.bUndo || B.bUndo);
			TestEqual(What + TEXT(": the System source left set"), B.Source, EEditSource::System);
		}
	}

	Config->RemoveFromRoot();
	VoxelConfig->RemoveFromRoot();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
