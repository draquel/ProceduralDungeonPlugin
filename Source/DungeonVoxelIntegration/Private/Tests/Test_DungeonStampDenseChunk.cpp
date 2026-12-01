// Test_DungeonStampDenseChunk.cpp — the game thread's part of a planned stamp's dense chunk (G317).
//
// A planned stamp writes a chunk a tick (G280) in one call (G291); VoxelDemo's densest chunk, 68,468 Set voxels, was 2.4 to
// 6.2 ms from one world to the next: the call writes about 3 MB of the chunk's new layer (its map's elements and buckets) on
// the game thread, and that pass's speed follows the memory traffic of the moment, not its own work. The plan, made on a
// worker, now makes each chunk's layer map too (in the order the write would make it), and the write moves it into an
// empty layer.
//
// - Dungeon.Stamp.DenseChunkWrite: a dungeon planned on a 64-voxel chunk lattice (its densest chunk tens of thousands of
//   voxels), with a validator that lets System edits through and says so, as the POI claims' does. The densest chunk
//   written as the POI bridge writes it (ApplyPlannedChunks, Local, outside the history) into a fresh manager, against the
//   same voxels written into a fresh manager by ApplySetVoxelsInChunk (the G291 write), the least of several runs of each:
//   the stamp's write takes at most a quarter of the reference's time, and both leave the same edits file. A ratio of two
//   writes on the same machine, so a loaded machine slows both.

#include "Misc/AutomationTest.h"
#include "DungeonVoxelTestFixtures.h"
#include "DungeonConfiguration.h"
#include "DungeonTypes.h"
#include "DungeonVoxelConfig.h"
#include "DungeonVoxelStamper.h"
#include "HAL/FileManager.h"
#include "IVoxelEditValidator.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "VoxelEditManager.h"
#include "VoxelEditTypes.h"
#include "VoxelWorldConfiguration.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace DungeonStampDenseChunkTest
{
	using namespace DungeonVoxelTesting;

	constexpr int32 ChunkSize = 64;
	constexpr float VoxelSize = 50.0f;
	constexpr int32 Runs = 7;

	/** Lets every edit but a player's through, and says so, as the POI claims' validator does (FPOIClaimEditValidator). */
	class FPassSystemValidator final : public IVoxelEditValidator
	{
	public:
		virtual bool CanApplyEdit(const FVector& WorldPos, EEditSource Source) const override
		{
			return Source != EEditSource::Player;
		}
		virtual bool AcceptsEveryEdit(EEditSource Source) const override
		{
			return Source != EEditSource::Player;
		}
	};

	UVoxelEditManager* MakeManager(const IVoxelEditValidator* Validator)
	{
		UVoxelWorldConfiguration* Config = NewObject<UVoxelWorldConfiguration>();
		Config->ChunkSize = ChunkSize;
		Config->VoxelSize = VoxelSize;
		Config->WorldOrigin = FVector::ZeroVector;
		UVoxelEditManager* Manager = NewObject<UVoxelEditManager>();
		Manager->Initialize(Config);
		Manager->SetEditValidator(Validator);
		Manager->SetEditReplication(EVoxelEditReplication::Local);
		return Manager;
	}

	TArray<uint8> EditsFile(UVoxelEditManager* Manager, const TCHAR* Name)
	{
		TArray<uint8> Bytes;
		const FString File = FPaths::Combine(FPaths::AutomationTransientDir(), FString::Printf(TEXT("DenseChunk_%s.vedits"), Name));
		if (Manager->SaveEditsToFile(File))
		{
			FFileHelper::LoadFileToArray(Bytes, *File);
			IFileManager::Get().Delete(*File);
		}
		return Bytes;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDungeonStampDenseChunkTest, "Dungeon.Stamp.DenseChunkWrite",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FDungeonStampDenseChunkTest::RunTest(const FString& Parameters)
{
	using namespace DungeonStampDenseChunkTest;
	UDungeonConfiguration* Config = MakeConfig();
	UDungeonVoxelConfig* VoxelConfig = MakeVoxelConfig(3);
	const FDungeonResult Result = Generate(Config);
	const FPassSystemValidator Validator;
	FDungeonStampWorldLayout Layout;
	Layout.WorldOrigin = FVector::ZeroVector;
	Layout.VoxelSize = VoxelSize;
	Layout.ChunkSize = ChunkSize;
	const FVector Offset(37.0, 61.0, -1500.0);

	auto Plan = [&](FDungeonPlannedStamp& Out)
	{
		return UDungeonVoxelStamper::PlanStampInFrame(Result, Layout, Offset, EDungeonStampMode::CarveOnly, VoxelConfig,
			FTransform::Identity, Out) && Out.bValid;
	};
	FDungeonPlannedStamp First;
	if (!TestTrue(TEXT("The dungeon generates and is planned (non-vacuous)"), Result.Rooms.Num() > 0 && Plan(First)))
	{
		Config->RemoveFromRoot();
		VoxelConfig->RemoveFromRoot();
		return false;
	}
	int32 Densest = 0;
	for (int32 Index = 1; Index < First.Chunks.Num(); ++Index)
	{
		Densest = First.Chunks[Index].Writes.Num() > First.Chunks[Densest].Writes.Num() ? Index : Densest;
	}
	const FDungeonStampChunkWrites& Chunk = First.Chunks[Densest];
	const int32 Count = Chunk.Writes.Num();
	TestTrue(TEXT("The densest chunk is dense (over 20,000 voxels)"), Count > 20000);

	// The reference: the same voxels in one call into a fresh layer (the G291 write).
	TArray<FVoxelChunkSetVoxel> Voxels;
	for (const FDungeonStampWrite& Write : Chunk.Writes)
	{
		Voxels.Add({ Write.Index - Chunk.ChunkCoord * ChunkSize, FVoxelData::Unpack(Write.PackedVoxel) });
	}
	double Reference = TNumericLimits<double>::Max();
	TArray<uint8> ReferenceFile;
	for (int32 Run = 0; Run < Runs; ++Run)
	{
		UVoxelEditManager* Manager = MakeManager(&Validator);
		Manager->BeginEditOperation(TEXT("Reference"), /*bAddToUndoHistory=*/false);
		Manager->SetEditSource(EEditSource::System);
		const double Start = FPlatformTime::Seconds();
		const int32 Taken = Manager->ApplySetVoxelsInChunk(Chunk.ChunkCoord, Voxels, /*bKeepChangeRecord=*/false);
		Reference = FMath::Min(Reference, FPlatformTime::Seconds() - Start);
		Manager->EndEditOperation();
		TestEqual(TEXT("The reference takes every voxel"), Taken, Count);
		if (Run == 0)
		{
			ReferenceFile = EditsFile(Manager, TEXT("Reference"));
		}
	}

	// The stamp's write of the chunk, a fresh plan each run (the worker's part, untimed).
	double Stamp = TNumericLimits<double>::Max();
	TArray<uint8> StampFile;
	for (int32 Run = 0; Run < Runs; ++Run)
	{
		FDungeonPlannedStamp Planned;
		if (!TestTrue(TEXT("Planned again"), Plan(Planned) && Planned.Chunks.Num() == First.Chunks.Num()))
		{
			break;
		}
		UVoxelEditManager* Manager = MakeManager(&Validator);
		const double Start = FPlatformTime::Seconds();
		const int32 Taken = UDungeonVoxelStamper::ApplyPlannedChunks(Manager, Planned, Densest, 1);
		Stamp = FMath::Min(Stamp, FPlatformTime::Seconds() - Start);
		TestEqual(TEXT("The stamp takes every voxel of the chunk"), Taken, Count);
		if (Run == 0)
		{
			StampFile = EditsFile(Manager, TEXT("Stamp"));
		}
	}

	const double Ratio = Stamp / FMath::Max(Reference, 1.0e-9);
	AddInfo(FString::Printf(TEXT("[DenseChunkWrite] %d voxels in chunk %s: the stamp's write %.3f ms, the one-call write %.3f ms, ratio %.3f"),
		Count, *Chunk.ChunkCoord.ToString(), Stamp * 1000.0, Reference * 1000.0, Ratio));
	TestTrue(TEXT("The same edits file (non-vacuous)"), StampFile.Num() > Count * 10 && StampFile == ReferenceFile);
	TestTrue(FString::Printf(TEXT("The stamp's write of a dense chunk is at most a quarter of the one-call write (%.3f)"), Ratio), Ratio <= 0.25);

	Config->RemoveFromRoot();
	VoxelConfig->RemoveFromRoot();
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
