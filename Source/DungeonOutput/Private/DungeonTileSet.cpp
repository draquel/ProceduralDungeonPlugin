#include "DungeonTileSet.h"
#include "DungeonWallProfileConformance.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInterface.h"

UDungeonTileSet::UDungeonTileSet()
{
	// A fresh tileset gets the base tile types pointing at the engine cube, so it renders something
	// immediately. Assets saved with the Slots layout overwrite it on Serialize.
	PopulateDefaultSlots();
}

void UDungeonTileSet::PopulateDefaultSlots()
{
	const FSoftObjectPath DefaultCube(TEXT("/Engine/BasicShapes/Cube.Cube"));
	// Do NOT add new tile types here once tilesets exist: a TMap property serializes as a delta
	// against the class default, so a key added to the default appears in every already-saved
	// tileset on load (as the engine cube) until that asset is re-saved. WallPartition is left
	// out for that reason — an unset partition slot falls back to WallSegment in the mapper.
	static const EDungeonTileType BaseTypes[] = {
		EDungeonTileType::RoomFloor, EDungeonTileType::HallwayFloor,
		EDungeonTileType::RoomCeiling, EDungeonTileType::HallwayCeiling,
		EDungeonTileType::WallSegment, EDungeonTileType::DoorFrame,
		EDungeonTileType::EntranceFrame, EDungeonTileType::StaircaseMesh,
	};
	for (EDungeonTileType Type : BaseTypes)
	{
		FDungeonTileSlot Slot;
		Slot.Mesh = TSoftObjectPtr<UStaticMesh>(DefaultCube);
		Slots.Add(Type, Slot);
	}
}

const FDungeonTileSlot& UDungeonTileSet::GetSlot(EDungeonTileType Type) const
{
	static const FDungeonTileSlot Empty;
	const FDungeonTileSlot* Found = Slots.Find(Type);
	return Found ? *Found : Empty;
}

bool UDungeonTileSet::IsValid() const
{
	for (const TPair<EDungeonTileType, FDungeonTileSlot>& Pair : Slots)
	{
		if (Pair.Value.IsActive())
		{
			return true;
		}
	}
	return false;
}

namespace DungeonTileSetBuildAssets
{
	/**
	 * One piece's names, by the rules of FDungeonTileMapper::MapToTiles (AddPiece) and ADungeonActor::BeginBuild (the
	 * batches' resolve): a piece with a weight of 0 is never placed and loads nothing; a module (on any slot but the
	 * staircase's) is read by the mapper, and its elements' meshes and material overrides by the batches; a module with no
	 * element mesh, the staircase's slot and a slot without a module are fitted by their mesh's bounds.
	 * @return False when the piece's module is not in memory yet (its elements are named once it is).
	 */
	static bool AddPiece(EDungeonTileType Type, const TSoftObjectPtr<UStaticMesh>& Mesh,
		const TSoftObjectPtr<UDungeonTileModule>& ModulePtr, float Weight, TArray<FSoftObjectPath>& OutAssets)
	{
		if (Weight <= 0.0f)
		{
			return true;
		}
		if (!ModulePtr.IsNull() && Type != EDungeonTileType::StaircaseMesh)
		{
			OutAssets.AddUnique(ModulePtr.ToSoftObjectPath());
			const UDungeonTileModule* Module = ModulePtr.Get();
			if (!Module)
			{
				return false;
			}
			if (Module->HasGeometry())
			{
				for (const FDungeonModuleElement& Element : Module->Elements)
				{
					if (Element.Mesh.IsNull())
					{
						continue;
					}
					OutAssets.AddUnique(Element.Mesh.ToSoftObjectPath());
					if (!Element.MaterialOverride.IsNull())
					{
						OutAssets.AddUnique(Element.MaterialOverride.ToSoftObjectPath());
					}
				}
				return true;
			}
		}
		if (!Mesh.IsNull())
		{
			OutAssets.AddUnique(Mesh.ToSoftObjectPath());
		}
		return true;
	}

	static bool AddSlot(EDungeonTileType Type, const FDungeonTileSlot& Slot, TArray<FSoftObjectPath>& OutAssets)
	{
		bool bWhole = AddPiece(Type, Slot.Mesh, Slot.Module, Slot.Weight, OutAssets);
		for (const FDungeonTileVariant& Variant : Slot.Variants)
		{
			bWhole &= AddPiece(Type, Variant.Mesh, Variant.Module, Variant.Weight, OutAssets);
		}
		return bWhole;
	}
}

bool UDungeonTileSet::GetBuildAssets(TArray<FSoftObjectPath>& OutAssets) const
{
	// The pieces in the mapper's order: per tile type its base slot, then each room-type override's slot for the type.
	bool bWhole = true;
	for (int32 i = 0; i < FDungeonTileMapResult::TypeCount; ++i)
	{
		const EDungeonTileType Type = static_cast<EDungeonTileType>(i);
		bWhole &= DungeonTileSetBuildAssets::AddSlot(Type, GetSlot(Type), OutAssets);
		for (const TPair<EDungeonRoomType, FDungeonRoomTypeOverride>& Override : RoomTypeOverrides)
		{
			if (const FDungeonTileSlot* Slot = Override.Value.Slots.Find(Type))
			{
				bWhole &= DungeonTileSetBuildAssets::AddSlot(Type, *Slot, OutAssets);
			}
		}
	}
	return bWhole;
}

TArray<FString> UDungeonTileSet::CheckWallProfile() const
{
	TArray<FString> Issues;
	FDungeonWallProfileConformance::Check(*this, Issues);
	FDungeonWallProfileConformance::CheckCollision(*this, Issues);
	return Issues;
}
