#include "AbstractInstanceInterface.h"
#include "AbstractInstanceManager.h"
#include "Algo/AllOf.h"
#include "Buildables/FGBuildableConveyorBelt.h"
#include "Buildables/FGBuildableConveyorLift.h"
#include "Buildables/FGBuildableFoundation.h"
#include "Buildables/FGBuildablePassthrough.h"
#include "Buildables/FGBuildablePassthroughPipeHyper.h"
#include "Buildables/FGBuildablePipeHyper.h"
#include "Buildables/FGBuildablePipeline.h"
#include "Buildables/FGBuildableWall.h"
#include "Buildables/FGBuildableWallPassthrough.h"
#include "Components/SplineComponent.h"
#include "Engine/OverlapResult.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Equipment/FGBuildGun.h"
#include "Equipment/FGBuildGunBuild.h"
#include "Equipment/FGBuildGunDismantle.h"
#include "FGBuildableSubsystem.h"
#include "FGCentralStorageSubsystem.h"
#include "FGCharacterPlayer.h"
#include "FGFactoryConnectionComponent.h"
#include "FGInventoryComponent.h"
#include "FGInventoryLibrary.h"
#include "FGInputLibrary.h"
#include "FGLightweightBuildableSubsystem.h"
#include "FGPipeConnectionComponent.h"
#include "FGPlayerState.h"
#include "FGRecipe.h"
#include "FGRecipeManager.h"
#include "FGConstructDisqualifier.h"
#include "FGDismantleInterface.h"
#include "GameFramework/PlayerController.h"
#include "Hologram/FGBuildableHologram.h"
#include "Hologram/FGConveyorBeltHologram.h"
#include "Hologram/FGConveyorLiftHologram.h"
#include "Hologram/FGPipelineHologram.h"
#include "Hologram/FGWallPassthroughHologram.h"
#include "HAL/PlatformTime.h"
#include "Hologram/HologramHelpers.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "InstanceData.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "Patching/NativeHookManager.h"
#include "StaticMeshResources.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogAutomaticHoles, Log, All);
DEFINE_LOG_CATEGORY_STATIC(LogAutomaticHolesCost, Log, All);

class FAutomaticHolesLiftAccess
{
public:
    static float& MaximumHeight(AFGConveyorLiftHologram* Hologram) { return Hologram->mMaximumHeight; }
    static float MaximumHeight(const AFGConveyorLiftHologram* Hologram) { return Hologram->mMaximumHeight; }
    static float CostLength(const AFGConveyorLiftHologram* Hologram) { return Hologram->mMeshHeight; }
    static bool IsAimingEndpoint(const AFGConveyorLiftHologram* Hologram) { return Hologram->mActivePointIdx == 1; }
    static FVector Endpoint(const AFGConveyorLiftHologram* Hologram)
    {
        return Hologram->GetActorLocation() + FVector::UpVector * Hologram->mTopTransform.GetTranslation().Z;
    }

    static bool HasFloorHole(const AFGConveyorLiftHologram* Hologram, int32 Index)
    {
        const auto& Holes = Hologram->mSnappedPassthroughs;
        return Holes.IsValidIndex(Index) && Holes[Index];
    }

    template<typename HandlerType>
    static FDelegateHandle HookHeight(HandlerType Handler)
    {
        return SUBSCRIBE_METHOD(AFGConveyorLiftHologram::UpdateTopTransform, Handler);
    }

    static void UnhookHeight(FDelegateHandle Handle)
    {
        UNSUBSCRIBE_METHOD(AFGConveyorLiftHologram::UpdateTopTransform, Handle);
    }
};

class FAutomaticHolesPipeAccess
{
public:
    static const USplineComponent* Spline(const AFGPipelineHologram* Hologram) { return Hologram->mSplineComponent; }
    static float CostLength(const AFGPipelineHologram* Hologram)
    {
        return Hologram->mMeshLength * AFGBuildablePipeBase::PIPE_COST_LENGTH_MULTIPLIER;
    }
    static float& MaximumLength(AFGPipelineHologram* Hologram) { return Hologram->mMaxSplineLength; }
    static float MaximumLength(const AFGPipelineHologram* Hologram) { return Hologram->mMaxSplineLength; }
    static bool HasFloorHole(const AFGPipelineHologram* Hologram, int32 Index)
    {
        const auto& Holes = Hologram->mSnappedPassthroughs;
        const auto* Connection = Hologram->mSnappedConnectionComponents[Index].Get();
        const auto* Target = Connection ? Connection->GetOwner() : nullptr;
        return (Holes.IsValidIndex(Index) && Holes[Index]) ||
            (Target && Target->IsA<AFGBuildablePassthroughPipeHyper>());
    }

    template<typename HandlerType>
    static FDelegateHandle HookValidation(HandlerType Handler)
    {
        return SUBSCRIBE_METHOD(AFGPipelineHologram::ValidatePipeline, Handler);
    }

    static void UnhookValidation(FDelegateHandle Handle)
    {
        UNSUBSCRIBE_METHOD(AFGPipelineHologram::ValidatePipeline, Handle);
    }

    template<typename HandlerType>
    static FDelegateHandle HookPreview(HandlerType Handler)
    {
        return SUBSCRIBE_METHOD_VIRTUAL(AFGPipelineHologram::UpdateSplineComponent,
            GetMutableDefault<AFGPipelineHologram>(), Handler);
    }

    static void UnhookPreview(FDelegateHandle Handle)
    {
        UNSUBSCRIBE_METHOD(AFGPipelineHologram::UpdateSplineComponent, Handle);
    }
};

class FAutomaticHolesWallAccess
{
public:
    static void AdjustDepth(AFGWallPassthroughHologram* Hole, double Alignment)
    {
        Hole->mSnappedDepth /= Alignment;
    }
};

class FAutomaticHolesBeltAccess
{
public:
    static const USplineComponent* Spline(const AFGConveyorBeltHologram* Hologram) { return Hologram->mSplineComponent; }
    static float CostLength(const AFGConveyorBeltHologram* Hologram) { return Hologram->mMeshLength; }
    static float& MaximumLength(AFGConveyorBeltHologram* Hologram) { return Hologram->mMaxSplineLength; }

    template<typename HandlerType>
    static FDelegateHandle HookValidation(HandlerType Handler)
    {
        return SUBSCRIBE_METHOD(AFGConveyorBeltHologram::ValidateConveyorBelt, Handler);
    }

    static void UnhookValidation(FDelegateHandle Handle)
    {
        UNSUBSCRIBE_METHOD(AFGConveyorBeltHologram::ValidateConveyorBelt, Handle);
    }

    template<typename HandlerType>
    static FDelegateHandle HookPreview(HandlerType Handler)
    {
        return SUBSCRIBE_METHOD_VIRTUAL(AFGConveyorBeltHologram::UpdateSplineComponent,
            GetMutableDefault<AFGConveyorBeltHologram>(), Handler);
    }

    static void UnhookPreview(FDelegateHandle Handle)
    {
        UNSUBSCRIBE_METHOD(AFGConveyorBeltHologram::UpdateSplineComponent, Handle);
    }
};

namespace
{
    using FPlayerInputKey = bool (APlayerController::*)(const FInputKeyEventArgs&);

    constexpr float TraceStep = 100.0f;
    constexpr float TraceOverlap = 10.0f;
    constexpr float CoincidentFaceTolerance = 1.0f;
    constexpr float MinimumSegment = 100.0f;
    constexpr float MatchDistance = 25.0f;
    constexpr float ExtendedBuildRange = 250000.0f;
    constexpr float MinimumLiftEnd = 400.0f;
    constexpr float MinimumSplineEnd = 400.0f;
    constexpr double MinimumWallAlignment = 0.17;
    constexpr double MinimumFloorAlignment = 0.7;
    constexpr double FoundationSeamTolerance = 1.0;
    constexpr float JoinThickness = 100.0f;
    constexpr int32 FittingsPerExtra = 10;

    struct FPlacementCost
    {
        TArray<FItemAmount> Sections;
        TArray<FItemAmount> Fittings;
        TArray<FItemAmount> Supports;
        int32 PlannedFittings = 0;
    };

    struct FFinalPlacement
    {
        const AFGHologram* Hologram = nullptr;
        FPlacementCost Quote;
    };

    struct FRoutePurchase
    {
        const AFGHologram* Hologram;
        AFGBuildable* Route = nullptr;
        FPlacementCost ApprovedCost;
        int32 NewSupportCount = 0;
        TArray<FItemAmount> SupportCost;
        TArray<FItemAmount> BaseCost;
        TArray<FItemAmount> UnsplitCost;
        float CostLength = 0;
        float LengthLimit = 0;
        bool bNativeChargeDeferred = false;
    };

    thread_local FRoutePurchase* RoutePurchase = nullptr;
    thread_local const AFGHologram* PricingHologram = nullptr;
    thread_local FFinalPlacement* FinalPlacement = nullptr;

    struct FRouteQuote
    {
        TWeakObjectPtr<const AFGHologram> Hologram;
        TWeakObjectPtr<const UClass> Recipe;
        TArray<FInterpCurvePoint<FVector>> SplinePoints;
        FTransform Transform;
        FVector LiftEndpoint = FVector::ZeroVector;
        float Length = 0;
        float LengthLimit = 0;
        bool bStartFloor = false;
        bool bEndFloor = false;
        double ExpiresAt = 0;
        FPlacementCost Cost;
    };

    thread_local TOptional<FRouteQuote> CachedRouteQuote;

    // The native cost includes only active support holograms at either end.
    TArray<FItemAmount> NativeSupportCost(const AFGHologram* Hologram)
    {
        TArray<FItemAmount> Cost;
        for (const auto* Child : Hologram->GetHologramChildren())
        {
            if (Child && !Child->IsDisabled())
            {
                Cost.Append(Child->GetCost(true));
            }
        }
        return Cost;
    }

    void AppendCost(TArray<FItemAmount>& Total, const TArray<FItemAmount>& Base, int32 Multiplier = 1)
    {
        for (FItemAmount Item : Base)
        {
            Item.Amount *= Multiplier;
            Total.Add(Item);
        }
    }

    bool LogBuildCosts()
    {
        static const bool bEnabled = FParse::Param(FCommandLine::Get(), TEXT("AutomaticHolesCostLog"));
        return bEnabled;
    }

    FString FormatCost(const TArray<FItemAmount>& Cost)
    {
        TArray<FString> Items;
        Items.Reserve(Cost.Num());
        for (const FItemAmount& Item : Cost)
        {
            Items.Add(FString::Printf(TEXT("%s=%d"), *GetNameSafe(Item.ItemClass.Get()), Item.Amount));
        }
        Items.Sort();
        return Items.IsEmpty() ? TEXT("-") : FString::Join(Items, TEXT(", "));
    }

    TArray<FItemAmount> CountsFromStacks(const TArray<FInventoryStack>& Stacks)
    {
        TArray<FItemAmount> Items;
        for (const auto& Stack : Stacks)
        {
            if (Stack.HasItems())
            {
                Items.Emplace(Stack.Item.GetItemClass(), Stack.NumItems);
            }
        }
        return Items;
    }

    using FItemCounts = TMap<TSubclassOf<UFGItemDescriptor>, int32>;

    FItemCounts CountItems(const TArray<FItemAmount>& Items)
    {
        FItemCounts Counts;
        for (const FItemAmount& Item : Items)
        {
            Counts.FindOrAdd(Item.ItemClass) += Item.Amount;
        }
        return Counts;
    }

    FString FormatChanges(const FItemCounts& Before, const FItemCounts& After)
    {
        TArray<FString> Changes;
        for (const auto& Item : Before)
        {
            const int32 NewCount = After.FindRef(Item.Key);
            if (NewCount != Item.Value)
            {
                Changes.Add(FString::Printf(TEXT("%s=%d->%d (%+d)"), *GetNameSafe(Item.Key.Get()),
                    Item.Value, NewCount, NewCount - Item.Value));
            }
        }
        for (const auto& Item : After)
        {
            if (!Before.Contains(Item.Key) && Item.Value != 0)
            {
                Changes.Add(FString::Printf(TEXT("%s=0->%d (%+d)"), *GetNameSafe(Item.Key.Get()), Item.Value, Item.Value));
            }
        }
        Changes.Sort();
        return Changes.IsEmpty() ? TEXT("-") : FString::Join(Changes, TEXT(", "));
    }

    struct FInventoryCostLog
    {
        UFGInventoryComponent* Inventory = nullptr;
        AFGCentralStorageSubsystem* Depot = nullptr;
        FItemCounts BackpackBefore;
        FItemCounts DepotBefore;
        const TCHAR* Event;
        uint64 Id = 0;

        FInventoryCostLog(const TCHAR* InEvent, AFGCharacterPlayer* Player) : Event(InEvent)
        {
            if (!LogBuildCosts() || !Player)
            {
                return;
            }
            Inventory = Player->GetInventory();
            if (Inventory)
            {
                static uint64 NextId = 0;
                Id = ++NextId;
                Depot = AFGCentralStorageSubsystem::Get(Player->GetWorld());
                BackpackBefore = BackpackCounts();
                DepotBefore = DepotCounts();
                UE_LOG(LogAutomaticHolesCost, Display, TEXT("%s id=%llu no_build_cost=%d depot_containers=%d"),
                    Event, Id, Inventory->GetNoBuildCost(), Depot ? Depot->GetCentralStorageContainers().Num() : 0);
            }
        }

        ~FInventoryCostLog()
        {
            if (IsValid(Inventory))
            {
                UE_LOG(LogAutomaticHolesCost, Display, TEXT("%s id=%llu backpack=[%s] depot=[%s]"),
                    Event, Id, *FormatChanges(BackpackBefore, BackpackCounts()), *FormatChanges(DepotBefore, DepotCounts()));
            }
        }

        FItemCounts BackpackCounts() const
        {
            TArray<FInventoryStack> Stacks;
            Inventory->GetInventoryStacks(Stacks);
            return CountItems(CountsFromStacks(Stacks));
        }

        FItemCounts DepotCounts() const
        {
            TArray<FItemAmount> Items;
            if (IsValid(Depot))
            {
                Depot->GetAllItemsFromCentralStorage(Items);
            }
            return CountItems(Items);
        }
    };

    thread_local uint64 DismantleLogId = 0;
    thread_local bool bLoggingOverflow = false;

    void LogOverflow(const TArray<FInventoryStack>& Refund)
    {
        UE_LOG(LogAutomaticHolesCost, Display, TEXT("dismantle id=%llu overflow=[%s]"),
            DismantleLogId, *FormatCost(CountsFromStacks(Refund)));
    }

    AFGCharacterPlayer* GetBuilder(const AFGHologram* Hologram)
    {
        if (auto* Player = Cast<AFGCharacterPlayer>(Hologram->GetConstructionInstigator()))
        {
            return Player;
        }
        const auto* Gun = Cast<AFGBuildGun>(Hologram->GetOwner());
        return Gun ? Gun->GetInstigatorCharacter() : Cast<AFGCharacterPlayer>(Hologram->GetInstigator());
    }

    bool IsBuildModifierHeld(APlayerController* Controller)
    {
        if (!Controller || !Controller->IsLocalController())
        {
            return false;
        }

        static const FName MappingName(TEXT("AutomaticHoles.BuildModifier"));
        FKey Key;
        TArray<FKey> Modifiers;
        return UFGInputLibrary::GetCurrentMappingForAction(Controller, MappingName, Key, Modifiers) &&
            Key.IsValid() && Controller->IsInputKeyDown(Key) &&
            Algo::AllOf(Modifiers, [Controller](const FKey& Modifier) { return Controller->IsInputKeyDown(Modifier); });
    }

    bool IsBuildModifierHeld(const AFGCharacterPlayer* Player)
    {
        return IsBuildModifierHeld(Player ? Cast<APlayerController>(Player->GetController()) : nullptr);
    }

    bool IsLocalRoutePlacement(const AFGHologram* Hologram)
    {
        if (!Hologram || !Hologram->HasAuthority() || Hologram->GetParentHologram() || Hologram->GetUpgradedActor())
        {
            return false;
        }
        const auto* Player = GetBuilder(Hologram);
        const auto* Controller = Player ? Cast<APlayerController>(Player->GetController()) : nullptr;
        return Controller && Controller->IsLocalController();
    }

    bool CanExtendRoute(const AFGHologram* Hologram)
    {
        return IsLocalRoutePlacement(Hologram) && IsBuildModifierHeld(GetBuilder(Hologram));
    }

    bool IsExtendedLift(float Height, float Limit)
    {
        return Limit >= 2 * MinimumLiftEnd && Height > Limit + KINDA_SMALL_NUMBER;
    }

    struct FRoute
    {
        const AActor* Actor;
        AFGBuildable* Buildable = nullptr;
        bool bBelt;
        bool bPipe;
        bool bHypertube;
        bool bLift;
        const USplineComponent* Spline = nullptr;
        AFGBuildableConveyorLift* Lift = nullptr;
        float Length = 0;
        float LiftStart = 0;

        explicit FRoute(AFGBuildable* Buildable)
            : Actor(Buildable), Buildable(Buildable), bBelt(Buildable->IsA<AFGBuildableConveyorBelt>()),
              bPipe(Buildable->IsA<AFGBuildablePipeline>()), bHypertube(Buildable->IsA<AFGBuildablePipeHyper>()),
              bLift(Buildable->IsA<AFGBuildableConveyorLift>())
        {
            if (const auto* Belt = Cast<AFGBuildableConveyorBelt>(Buildable))
            {
                Spline = Belt->GetSplineComponent();
            }
            else if (const auto* Pipe = Cast<AFGBuildablePipeBase>(Buildable))
            {
                Spline = Pipe->GetSplineComponent();
            }
            else if (auto* ConveyorLift = Cast<AFGBuildableConveyorLift>(Buildable))
            {
                Lift = ConveyorLift;
                Length = Lift->GetHeight();
            }
            if (Spline)
            {
                Length = Spline->GetSplineLength();
            }
        }

        FRoute(const AFGHologram* Hologram, const USplineComponent* InSpline)
            : Actor(Hologram), bBelt(Hologram->IsA<AFGConveyorBeltHologram>()),
              bPipe(Hologram->IsA<AFGPipelineHologram>()),
              bHypertube(Hologram->GetBuildClass() && Hologram->GetBuildClass()->IsChildOf<AFGBuildablePipeHyper>()),
              bLift(Hologram->IsA<AFGConveyorLiftHologram>()),
              Spline(InSpline), Length(Spline ? Spline->GetSplineLength() : CastChecked<AFGConveyorLiftHologram>(Hologram)->GetHeight())
        {
        }

        FVector At(float Distance) const
        {
            if (Spline)
            {
                return Spline->GetLocationAtDistanceAlongSpline(Distance, ESplineCoordinateSpace::World);
            }
            // Use the shaft center through both upwards and downwards builds.
            const double Z = Lift ? Lift->GetTopTransform().GetTranslation().Z
                : FAutomaticHolesLiftAccess::Endpoint(CastChecked<AFGConveyorLiftHologram>(Actor)).Z - Actor->GetActorLocation().Z;
            return Actor->GetActorLocation() + FVector::UpVector * FMath::CopySign(LiftStart + Distance, Z);
        }

        float ClosestOffset(const FVector& Position) const
        {
            if (Spline)
            {
                return Spline->GetDistanceAlongSplineAtLocation(Position, ESplineCoordinateSpace::World);
            }
            return FMath::Abs(Position.Z - At(0).Z);
        }
    };

    struct FSurface
    {
        FHitResult Hit;
        float Offset;
    };

    struct FCrossing
    {
        FHitResult Entry;
        FVector Center;
        float Offset;
        bool bFloor;
        bool bLiftJoin = false;
        FVector WallAxis = FVector::ZeroVector;
        bool bOverlappingWalls = false;
        bool bSampledBeltOpening = false;
        TArray<FHitResult, TInlineAllocator<1>> AlternateFloorHits;
    };

    struct FPlacedHole
    {
        AFGBuildable* Buildable;
        FCrossing Crossing;
    };

    AFGBuildable* ResolveSurfaceInstance(const FInstanceHandle& Handle)
    {
        if (auto* Owner = Cast<AFGBuildable>(AAbstractInstanceManager::GetOwnerByHandle(Handle)))
        {
            if (Owner->IsA<AFGBuildableFoundation>() || Owner->IsA<AFGBuildableWall>())
            {
                return Owner;
            }
        }

        FLightweightBuildableInstanceRef Ref;
        if (AFGLightweightBuildableSubsystem::ResolveLightweightInstance(Handle, Ref))
        {
            const UClass* Class = Ref.GetBuildableClass().Get();
            if (Class && (Class->IsChildOf(AFGBuildableFoundation::StaticClass()) ||
                Class->IsChildOf(AFGBuildableWall::StaticClass())))
            {
                return Ref.SpawnTemporaryBuildable();
            }
        }
        return nullptr;
    }

    void ResolveSurfaceActor(AAbstractInstanceManager* Manager, FHitResult& Hit)
    {
        if (!Manager || Cast<AFGBuildable>(Hit.GetActor()))
        {
            return;
        }
        FInstanceHandle Handle;
        if (Manager->ResolveHit(Hit, Handle))
        {
            if (AFGBuildable* Surface = ResolveSurfaceInstance(Handle))
            {
                Hit.HitObjectHandle = FActorInstanceHandle(Surface);
            }
        }
    }

    bool IsSameSurface(const FHitResult& First, const FHitResult& Second)
    {
        const auto* A = Cast<AFGBuildable>(First.GetActor());
        const auto* B = Cast<AFGBuildable>(Second.GetActor());
        // The lightweight subsystem can resolve faces through different temporary actors.
        return A == B || (A && B && A->GetIsLightweightTemporary() && B->GetIsLightweightTemporary() &&
            A->GetClass() == B->GetClass() && A->GetRuntimeDataIndex() != INDEX_NONE &&
            A->GetRuntimeDataIndex() == B->GetRuntimeDataIndex());
    }

    bool AreCoLocatedSolidWalls(const AActor* First, const AActor* Second)
    {
        const auto* A = Cast<AFGBuildableWall>(First);
        const auto* B = Cast<AFGBuildableWall>(Second);
        if (!A || !B || A->mWallType != EBuildableWallType::BWT_Normal ||
            B->mWallType != EBuildableWallType::BWT_Normal || !FMath::IsNearlyZero(A->mAngularDepth) ||
            !FMath::IsNearlyZero(B->mAngularDepth) || !FMath::IsNearlyEqual(A->mWidth, B->mWidth) ||
            !FMath::IsNearlyEqual(A->mHeight, B->mHeight) || !FMath::IsNearlyEqual(A->mElevation, B->mElevation))
        {
            return false;
        }

        const FTransform& FirstTransform = A->GetActorTransform();
        const FTransform& SecondTransform = B->GetActorTransform();
        // A straight panel covers the same wall position when built facing the other way.
        FTransform ReversedTransform = SecondTransform;
        ReversedTransform.ConcatenateRotation(FQuat(FVector::UpVector, UE_PI));
        return FirstTransform.Equals(SecondTransform, KINDA_SMALL_NUMBER) ||
            FirstTransform.Equals(ReversedTransform, KINDA_SMALL_NUMBER);
    }

    TArray<FCrossing> FindLiftCrossings(UWorld* World, const FVector& Start, const FVector& End,
        const AActor* Lift)
    {
        TArray<FCrossing> Crossings;
        const float Length = FMath::Abs(End.Z - Start.Z);
        if (Length < 2 * MinimumSegment)
        {
            return Crossings;
        }

        const FVector Midpoint = (Start + End) / 2;
        const FCollisionQueryParams Query(SCENE_QUERY_STAT(AutomaticHoles), false, Lift);
        const FCollisionObjectQueryParams Objects(FCollisionObjectQueryParams::AllObjects);
        TArray<FOverlapResult> Overlaps;
        World->OverlapMultiByObjectType(Overlaps, Midpoint, FQuat::Identity, Objects,
            FCollisionShape::MakeBox(FVector(5, 5, Length / 2)), Query);

        AAbstractInstanceManager* Instances = AAbstractInstanceManager::GetInstanceManager(World);
        TSet<const AFGBuildableFoundation*> Seen;
        for (const FOverlapResult& Overlap : Overlaps)
        {
            auto* Foundation = Cast<AFGBuildableFoundation>(Overlap.GetActor());
            if (!Foundation && Instances)
            {
                FInstanceHandle Handle;
                if (Instances->ResolveOverlap(Overlap, Handle))
                {
                    Foundation = Cast<AFGBuildableFoundation>(ResolveSurfaceInstance(Handle));
                }
            }
            if (!Foundation || Seen.Contains(Foundation) || Foundation->mIsFrame ||
                !FMath::IsNearlyZero(Foundation->mElevation) || Foundation->GetActorUpVector().Z < 0.999)
            {
                continue;
            }
            Seen.Add(Foundation);

            const FTransform& Transform = Foundation->GetActorTransform();
            const FVector LocalPoint = Transform.InverseTransformPosition(Midpoint);
            const double OutsideX = FMath::Abs(LocalPoint.X) - Foundation->mDepth / 2;
            const double OutsideY = FMath::Abs(LocalPoint.Y) - Foundation->mWidth / 2;
            if (OutsideX > FoundationSeamTolerance || OutsideY > FoundationSeamTolerance || Foundation->mHeight <= 0)
            {
                continue;
            }

            const FVector Center = Transform.TransformPosition(FVector(LocalPoint.X, LocalPoint.Y, 0));
            const FVector Face = Transform.TransformPosition(FVector(LocalPoint.X, LocalPoint.Y, Foundation->mHeight / 2));
            const double HalfThickness = Face.Z - Center.Z;
            const float Offset = FMath::Abs(Center.Z - Start.Z);
            if (Center.Z - HalfThickness < FMath::Min(Start.Z, End.Z) ||
                Face.Z > FMath::Max(Start.Z, End.Z) ||
                Offset < MinimumSegment || Offset > Length - MinimumSegment)
            {
                continue;
            }

            // The vanilla floor hologram snaps to a foundation surface. Aim at its top face
            // regardless of lift direction so the native placement also resolves its thickness.
            constexpr double FaceInset = 0.1;
            const double HalfDepth = FMath::Max(0.0, Foundation->mDepth / 2.0 - FaceInset);
            const double HalfWidth = FMath::Max(0.0, Foundation->mWidth / 2.0 - FaceInset);
            const FVector HitPoint = Transform.TransformPosition(FVector(
                FMath::Clamp(LocalPoint.X, -HalfDepth, HalfDepth),
                FMath::Clamp(LocalPoint.Y, -HalfWidth, HalfWidth), Foundation->mHeight / 2));
            FHitResult Hit(Foundation, Overlap.GetComponent(), HitPoint, FVector::UpVector);
            Hit.bBlockingHit = true;
            Hit.TraceStart = HitPoint + FVector::UpVector * 10;
            Hit.TraceEnd = HitPoint - FVector::UpVector * HalfThickness;
            // A seam is one lift split with multiple possible native snap targets.
            if (auto* Crossing = Crossings.FindByPredicate([&Center, &Face](const FCrossing& Candidate)
            {
                return Candidate.Center.Equals(Center, FoundationSeamTolerance) &&
                    FMath::IsNearlyEqual(Candidate.Entry.ImpactPoint.Z, Face.Z, FoundationSeamTolerance);
            }))
            {
                Crossing->AlternateFloorHits.Add(Hit);
            }
            else
            {
                Crossings.Add({Hit, Center, Offset, true});
            }
        }
        Crossings.Sort([](const FCrossing& Left, const FCrossing& Right) { return Left.Offset < Right.Offset; });
        return Crossings;
    }

    bool IsSurfaceForRoute(const FRoute& Route, const FHitResult& Hit, const FVector& IntoSurface)
    {
        const AActor* Actor = Hit.GetActor();
        const FVector& Normal = Hit.ImpactNormal;
        const double Alignment = -FVector::DotProduct(Normal, IntoSurface);
        if (const auto* Floor = Cast<AFGBuildableFoundation>(Actor))
        {
            return !Route.bBelt && !Floor->mIsFrame &&
                FMath::IsNearlyZero(Floor->mElevation) && FMath::Abs(Normal.Z) > 0.95 && Alignment > MinimumFloorAlignment;
        }
        if (const auto* Wall = Cast<AFGBuildableWall>(Actor))
        {
            return !Route.bLift && FMath::IsNearlyZero(Wall->mAngularDepth) &&
                FMath::Abs(FVector::DotProduct(Wall->GetActorForwardVector(), Normal)) > 0.95 &&
                Alignment > MinimumWallAlignment;
        }
        return false;
    }

    TArray<FCrossing> FindCrossings(const FRoute& Route, bool bSampleBeltOpening = false)
    {
        TArray<FSurface> Entries, Exits;
        const bool bBelt = Route.bBelt;
        const FVector SampleOffset = bSampleBeltOpening
            ? FVector::UpVector * AFGBuildableConveyorBase::DEFAULT_CONVEYOR_HEIGHT : FVector::ZeroVector;
        FCollisionQueryParams Query(SCENE_QUERY_STAT(AutomaticHoles), false, Route.Actor);
        UWorld* World = Route.Actor->GetWorld();
        AAbstractInstanceManager* Instances = AAbstractInstanceManager::GetInstanceManager(World);
        const FCollisionObjectQueryParams Objects(FCollisionObjectQueryParams::AllObjects);
        for (float Offset = 0; Offset < Route.Length;)
        {
            const float EndOffset = FMath::Min(Offset + TraceStep, Route.Length);
            // Overlap adjacent traces so a face on a sample boundary can be hit from outside.
            const float TraceStart = FMath::Max(0.0f, Offset - TraceOverlap);
            const float TraceEnd = FMath::Min(EndOffset + TraceOverlap, Route.Length);
            const FVector A = Route.At(TraceStart) + SampleOffset;
            const FVector B = Route.At(TraceEnd) + SampleOffset;
            const FVector Direction = (B - A).GetSafeNormal();
            TArray<FHitResult> Hits;

            World->LineTraceMultiByObjectType(Hits, A, B, Objects, Query);
            for (FHitResult& Hit : Hits)
            {
                ResolveSurfaceActor(Instances, Hit);
                if (!Hit.bStartPenetrating && IsSurfaceForRoute(Route, Hit, Direction))
                {
                    Entries.Add({Hit, FMath::Lerp(TraceStart, TraceEnd, Hit.Time)});
                }
            }

            Hits.Reset();
            World->LineTraceMultiByObjectType(Hits, B, A, Objects, Query);
            for (FHitResult& Hit : Hits)
            {
                ResolveSurfaceActor(Instances, Hit);
                if (!Hit.bStartPenetrating && IsSurfaceForRoute(Route, Hit, -Direction))
                {
                    Exits.Add({Hit, FMath::Lerp(TraceEnd, TraceStart, Hit.Time)});
                }
            }

            Offset = EndOffset;
        }

        Exits.Sort([](const FSurface& Left, const FSurface& Right) { return Left.Offset < Right.Offset; });
        TArray<FCrossing> Crossings;
        for (const FSurface& Entry : Entries)
        {
            const bool bFloor = Entry.Hit.GetActor()->IsA<AFGBuildableFoundation>();
            const auto* Exit = Exits.FindByPredicate([&Entry, bFloor](const FSurface& Candidate)
            {
                // Some wall collision faces lie on the same plane in both trace directions.
                const float MinimumExit = bFloor ? Entry.Offset : Entry.Offset - CoincidentFaceTolerance;
                return Candidate.Offset > MinimumExit &&
                    FVector::DotProduct(Entry.Hit.ImpactNormal, Candidate.Hit.ImpactNormal) < -0.95 &&
                    (IsSameSurface(Entry.Hit, Candidate.Hit) ||
                        (!bFloor && AreCoLocatedSolidWalls(Entry.Hit.GetActor(), Candidate.Hit.GetActor())));
            });
            if (!Exit)
            {
                continue;
            }

            const float Offset = (Entry.Offset + Exit->Offset) / 2;
            const FVector Center = Route.At(Offset);
            // A face can be near an endpoint even when both sections reach the minimum length at the split.
            const bool bPipeFloor = (Route.bPipe || Route.bHypertube) && bFloor;
            const float SplitOffset = bPipeFloor ? Route.ClosestOffset(Center) : Offset;
            const bool bUseSplitOffset = bBelt || bPipeFloor;
            const float FirstOffset = bUseSplitOffset ? SplitOffset : Entry.Offset;
            const float LastOffset = bUseSplitOffset ? SplitOffset : Exit->Offset;
            if (FirstOffset < MinimumSegment || LastOffset > Route.Length - MinimumSegment ||
                Crossings.ContainsByPredicate([Offset](const FCrossing& Other)
                {
                    return FMath::Abs(Other.Offset - Offset) < MatchDistance;
                }))
            {
                continue;
            }
            FCrossing Crossing{Entry.Hit, Center, Offset, bFloor};
            Crossing.bSampledBeltOpening = bSampleBeltOpening;
            if (!Crossing.bFloor)
            {
                Crossing.bOverlappingWalls = !IsSameSurface(Entry.Hit, Exit->Hit);
                const FVector FaceDelta = Exit->Hit.ImpactPoint - Entry.Hit.ImpactPoint;
                Crossing.WallAxis = FaceDelta.SizeSquared() <= FMath::Square(CoincidentFaceTolerance)
                    ? Route.Spline->GetDirectionAtDistanceAlongSpline(Offset, ESplineCoordinateSpace::World)
                    : FaceDelta.GetSafeNormal();
                if (-FVector::DotProduct(Crossing.WallAxis, Entry.Hit.ImpactNormal) <= MinimumWallAlignment)
                {
                    continue;
                }
            }
            Crossings.Add(Crossing);
        }
        Crossings.Sort([](const FCrossing& Left, const FCrossing& Right) { return Left.Offset < Right.Offset; });
        return Crossings;
    }

    const TCHAR* HoleRecipe(const FCrossing& Crossing, bool bPipe, bool bHypertube = false)
    {
        if (bHypertube)
        {
            return Crossing.bFloor
                ? TEXT("/Game/FactoryGame/Buildable/Factory/FoundationPassthrough/Recipe_FoundationPassthrough_Hypertube.Recipe_FoundationPassthrough_Hypertube_C")
                : TEXT("/Game/FactoryGame/Recipes/Buildings/Recipe_HyperTubeWallHole.Recipe_HyperTubeWallHole_C");
        }
        if (Crossing.bFloor)
        {
            return bPipe
                ? TEXT("/Game/FactoryGame/Buildable/Factory/FoundationPassthrough/Recipe_FoundationPassthrough_Pipe.Recipe_FoundationPassthrough_Pipe_C")
                : TEXT("/Game/FactoryGame/Buildable/Factory/FoundationPassthrough/Recipe_FoundationPassthrough_Lift.Recipe_FoundationPassthrough_Lift_C");
        }
        return bPipe
            ? TEXT("/Game/FactoryGame/Recipes/Buildings/Recipe_PipeSupportWallHole.Recipe_PipeSupportWallHole_C")
            : TEXT("/Game/FactoryGame/Buildable/Building/ConveyorHole/Recipe_ConveyorWallHole.Recipe_ConveyorWallHole_C");
    }

    TSubclassOf<UFGRecipe> GetLiftJoinRecipe(UWorld* World)
    {
        const FCrossing Floor{FHitResult{}, FVector::ZeroVector, 0, true};
        const auto* Recipes = AFGRecipeManager::Get(World);
        const auto Recipe = LoadClass<UFGRecipe>(nullptr, HoleRecipe(Floor, false));
        return Recipes && Recipe && Recipes->IsRecipeAvailable(Recipe) ? Recipe : nullptr;
    }

    TArray<FCrossing> PlanLiftCrossings(UWorld* World, const FVector& Start, const FVector& End,
        const AActor* Lift, float Limit, bool bStartSnapped, bool bEndSnapped)
    {
        auto Crossings = FindLiftCrossings(World, Start, End, Lift);
        const float Length = FMath::Abs(End.Z - Start.Z);
        if (!IsExtendedLift(Length, Limit))
        {
            return Crossings;
        }

        auto AddAirJoin = [&](int32 Index, float Offset)
        {
            const FVector Center = Start + FVector::UpVector * FMath::CopySign(Offset, End.Z - Start.Z);
            Crossings.Insert(FCrossing{FHitResult{}, Center, Offset, true, true}, Index);
        };

        // Only the free ends are subject to the normal length limit. Between
        // two floor holes the game supports one continuous lift section.
        if (Crossings.IsEmpty() && !bStartSnapped && !bEndSnapped)
        {
            if (Length <= 2 * Limit)
            {
                AddAirJoin(0, FMath::Min(Limit, Length - MinimumLiftEnd));
            }
            else
            {
                AddAirJoin(0, FMath::Min(Limit, Length - Limit - MinimumLiftEnd));
                AddAirJoin(1, Length - Limit);
            }
            return Crossings;
        }

        const float First = Crossings.IsEmpty() ? Length : Crossings[0].Offset;
        const float Last = Crossings.IsEmpty() ? 0 : Crossings.Last().Offset;
        if (!bStartSnapped && First > Limit)
        {
            AddAirJoin(0, FMath::Min(Limit, First - MinimumLiftEnd));
        }
        if (!bEndSnapped && Length - Last > Limit)
        {
            AddAirJoin(Crossings.Num(), FMath::Max(Length - Limit, Last + MinimumLiftEnd));
        }
        return Crossings;
    }

    bool HasHoleAt(UWorld* World, TSubclassOf<AFGBuildable> HoleClass, const FVector& Center, bool bFloor);

    TSubclassOf<UFGRecipe> FindLiftJoin(const FRoute& Route, const FCrossing& Crossing)
    {
        const auto Recipe = GetLiftJoinRecipe(Route.Actor->GetWorld());
        if (!Recipe)
        {
            return nullptr;
        }
        const auto HoleClass = AFGBuildable::GetBuildableClassFromRecipe(Recipe);
        return HoleClass && HoleClass->IsChildOf(AFGBuildablePassthrough::StaticClass()) &&
            !HasHoleAt(Route.Actor->GetWorld(), HoleClass, Crossing.Center, true) ? Recipe : nullptr;
    }

    TArray<FItemAmount> LiftJoinCost(UWorld* World, TSubclassOf<UFGRecipe> Recipe)
    {
        const auto HoleClass = AFGBuildable::GetBuildableClassFromRecipe(Recipe);
        const auto* Hole = CastChecked<AFGBuildablePassthrough>(HoleClass->GetDefaultObject());
        TArray<FItemAmount> Cost;
        AppendCost(Cost, UFGRecipe::GetIngredients(World, Recipe),
            AFGBuildable::GetCostMultiplierForLength(JoinThickness, Hole->GetCostSegmentLength()));
        return Cost;
    }

    AFGBuildable* BuildLiftJoin(const FRoute& Route, const FCrossing& Crossing, AFGCharacterPlayer* Player,
        TArray<FItemAmount>& OutCost)
    {
        UWorld* World = Player->GetWorld();
        auto* Subsystem = AFGBuildableSubsystem::Get(World);
        const auto Recipe = FindLiftJoin(Route, Crossing);
        if (!Subsystem || !Recipe)
        {
            return nullptr;
        }
        const auto HoleClass = AFGBuildable::GetBuildableClassFromRecipe(Recipe);

        const FTransform Transform(Route.Actor->GetActorRotation().Quaternion(), Crossing.Center);
        auto* Hole = Cast<AFGBuildablePassthrough>(Subsystem->BeginSpawnBuildable(HoleClass, Transform));
        if (Hole)
        {
            Hole->SetBuiltWithRecipe(Recipe);
            Hole->SetSnappedBuildingThickness_BeforeBeginPlay(JoinThickness);
            Hole->SetBuildEffectInstigator(Player);
            Hole->FinishSpawning(Transform);
            OutCost = LiftJoinCost(World, Recipe);
        }
        return Hole;
    }

    bool HasHoleAt(UWorld* World, TSubclassOf<AFGBuildable> HoleClass, const FVector& Center, bool bFloor)
    {
        for (TActorIterator<AFGBuildable> Hole(World, HoleClass); Hole; ++Hole)
        {
            const FVector Difference = Hole->GetActorLocation() - Center;
            const auto* FloorHole = Cast<AFGBuildablePassthroughBase>(*Hole);
            if (bFloor && FloorHole)
            {
                if (Difference.SizeSquared2D() < FMath::Square(MatchDistance) &&
                    FMath::Abs(Difference.Z) <= FloorHole->GetSnappedBuildingThickness() / 2 + MatchDistance)
                {
                    return true;
                }
            }
            else if (Difference.SizeSquared() < FMath::Square(MatchDistance))
            {
                return true;
            }
        }
        return false;
    }

    // Scope clearance exceptions to the route and any wall layers at this crossing.
    const AFGHologram* ValidatingHole = nullptr;
    const AActor* RouteToIgnore = nullptr;
    const AActor* WallLayerToIgnore = nullptr;

    AFGHologram* PrepareHoleAt(const FRoute& Route, const FCrossing& Crossing, AFGCharacterPlayer* Player,
        const TSubclassOf<UFGRecipe>& Recipe, const FVector& HoleCenter, const FHitResult& PlacementHit)
    {
        AFGHologram* Hole = AFGHologram::SpawnHologramFromRecipe(Recipe, Player, PlacementHit.Location, Player);
        if (!Hole)
        {
            UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not spawn the vanilla hole hologram [%s] at %.0f cm."),
                *Recipe->GetName(), Crossing.Offset);
            return nullptr;
        }
        bool bValid = false;
        ON_SCOPE_EXIT
        {
            if (!bValid)
            {
                Hole->Destroy();
            }
        };

        // The Build Gun resets the spawn-time disqualifier before updating and validating placement.
        Hole->ResetConstructDisqualifiers();
        if (!Hole->IsValidHitResult(PlacementHit))
        {
            UE_LOG(LogAutomaticHoles, Verbose, TEXT("Hole hologram [%s] rejected the crossing surface at %.0f cm."),
                *Recipe->GetName(), Crossing.Offset);
            return nullptr;
        }
        Hole->UpdateHologramPlacement(PlacementHit);

        const FVector Normal = PlacementHit.ImpactNormal;
        // The rectangular conveyor frame stays upright, even when the belt slopes.
        const FVector PathAxis = Route.bBelt ? Crossing.WallAxis.GetSafeNormal2D() : Crossing.WallAxis;
        if (auto* WallHole = Cast<AFGWallPassthroughHologram>(Hole);
            WallHole && !PathAxis.IsZero() && FMath::Abs(FVector::DotProduct(PathAxis, Normal)) < 0.99)
        {
            // Project the native depth onto the route axis so the rotated fitting still spans the wall.
            const FVector Axis = FVector::DotProduct(PathAxis, Hole->GetActorForwardVector()) < 0 ? -PathAxis : PathAxis;
            FAutomaticHolesWallAccess::AdjustDepth(WallHole, FMath::Abs(FVector::DotProduct(Axis, Normal)));
            Hole->SetActorLocationAndRotation(HoleCenter, Axis.Rotation());
            Hole->PostHologramPlacement(PlacementHit, false);
        }
        else
        {
            // Keep the native snap depth and remove the grid offset along the surface.
            const FVector Adjustment = FVector::VectorPlaneProject(HoleCenter - Hole->GetActorLocation(), Normal);
            Hole->SetActorLocation(Hole->GetActorLocation() + Adjustment);
        }
        {
            const TGuardValue<const AFGHologram*> HoleGuard(ValidatingHole, Hole);
            const TGuardValue<const AActor*> RouteGuard(RouteToIgnore, Route.Actor);
            const TGuardValue<const AActor*> WallGuard(WallLayerToIgnore,
                Crossing.bOverlappingWalls ? Crossing.Entry.GetActor() : nullptr);
            // Affordability is checked for the complete route by the Build Gun.
            Hole->ValidatePlacementAndCost(Player->GetInventory());
        }
        if (!Hole->CanConstruct())
        {
            if (UE_LOG_ACTIVE(LogAutomaticHoles, Verbose))
            {
                TArray<TSubclassOf<UFGConstructDisqualifier>> Reasons;
                Hole->GetConstructDisqualifiers(Reasons);
                const FString ReasonNames = FString::JoinBy(Reasons, TEXT(", "),
                    [](const TSubclassOf<UFGConstructDisqualifier>& Reason) { return GetNameSafe(Reason.Get()); });
                UE_LOG(LogAutomaticHoles, Verbose, TEXT("Hole hologram [%s] rejected placement at %.0f cm. Disqualifiers [%s]."),
                    *Recipe->GetName(), Crossing.Offset, *ReasonNames);
            }
            return nullptr;
        }

        bValid = true;
        return Hole;
    }

    AFGHologram* PrepareHole(const FRoute& Route, const FCrossing& Crossing, AFGCharacterPlayer* Player)
    {
        if (!Player || !Player->GetInventory())
        {
            return nullptr;
        }

        UWorld* World = Player->GetWorld();
        const auto* Recipes = AFGRecipeManager::Get(World);
        auto Recipe = LoadClass<UFGRecipe>(nullptr, HoleRecipe(Crossing, Route.bPipe, Route.bHypertube));
        if (!Recipes || !Recipe)
        {
            UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not resolve a vanilla hole recipe for %s at %.0f cm."),
                *GetNameSafe(Route.Actor->GetClass()), Crossing.Offset);
            return nullptr;
        }
        if (!Recipes->IsRecipeAvailable(Recipe))
        {
            UE_LOG(LogAutomaticHoles, Verbose, TEXT("Hole recipe is locked [%s] at %.0f cm."),
                *Recipe->GetName(), Crossing.Offset);
            return nullptr;
        }

        // The conveyor wall frame sits one standard conveyor height above the belt spline.
        const bool bBeltWall = !Crossing.bFloor && Route.bBelt;
        const FVector OpeningOffset = bBeltWall
            ? FVector::UpVector * AFGBuildableConveyorBase::DEFAULT_CONVEYOR_HEIGHT
            : FVector::ZeroVector;
        const FVector HoleCenter = Crossing.Center + OpeningOffset;
        const auto HoleClass = AFGBuildable::GetBuildableClassFromRecipe(Recipe);
        if (!HoleClass)
        {
            UE_LOG(LogAutomaticHoles, Warning, TEXT("Hole recipe [%s] has no buildable class."), *Recipe->GetName());
            return nullptr;
        }
        if (HasHoleAt(World, HoleClass, HoleCenter, Crossing.bFloor) ||
            (bBeltWall && HasHoleAt(World, HoleClass, Crossing.Center, false)))
        {
            UE_LOG(LogAutomaticHoles, Verbose, TEXT("Matching hole already exists at %.0f cm."), Crossing.Offset);
            return nullptr;
        }

        FHitResult PlacementHit = Crossing.Entry;
        const FVector PlacementOffset = Crossing.bSampledBeltOpening ? FVector::ZeroVector : OpeningOffset;
        PlacementHit.Location += PlacementOffset;
        PlacementHit.ImpactPoint += PlacementOffset;
        PlacementHit.TraceStart += PlacementOffset;
        PlacementHit.TraceEnd += PlacementOffset;
        if (auto* Hole = PrepareHoleAt(Route, Crossing, Player, Recipe, HoleCenter, PlacementHit))
        {
            return Hole;
        }
        for (const auto& Alternate : Crossing.AlternateFloorHits)
        {
            if (auto* Hole = PrepareHoleAt(Route, Crossing, Player, Recipe, HoleCenter, Alternate))
            {
                return Hole;
            }
        }
        return nullptr;
    }

    AFGBuildable* BuildHole(const FRoute& Route, const FCrossing& Crossing, AFGCharacterPlayer* Player,
        TArray<FItemAmount>& OutCost)
    {
        auto* Hole = PrepareHole(Route, Crossing, Player);
        if (!Hole)
        {
            return nullptr;
        }
        ON_SCOPE_EXIT { Hole->Destroy(); };
        OutCost = Hole->GetCost(true);
        TArray<AActor*> Children;
        return Cast<AFGBuildable>(Hole->Construct(Children, FNetConstructionID{}));
    }

    struct FPendingLiftFloor
    {
        const AFGBuildableConveyorLift* Original;
        const UClass* LiftClass;
        AFGBuildablePassthrough* Hole;
        FVector CrossingCenter;
    };

    const FPendingLiftFloor* PendingLiftFloor = nullptr;
    bool bLogNewLiftMesh = false;

    UFGPipeConnectionComponentBase* TubeEnd(AFGBuildablePipeHyper* Tube, int32 Index)
    {
        return Cast<UFGPipeConnectionComponentBase>(
            Index == 0 ? Tube->GetSplineConnection0() : Tube->GetSplineConnection1());
    }

    bool HasTubeFloorHole(AFGBuildablePipeHyper* Tube, int32 Index)
    {
        const auto* End = TubeEnd(Tube, Index);
        const auto* Connected = End ? End->GetConnection() : nullptr;
        const auto* Target = Connected ? Connected->GetOwner() : nullptr;
        return Target && Target->IsA<AFGBuildablePassthroughPipeHyper>();
    }

    TArray<AFGBuildable*> SplitHypertube(AFGBuildablePipeHyper* Tube, float Offset,
        AFGCharacterPlayer* Player, AFGBuildablePassthroughPipeHyper* Floor = nullptr)
    {
        auto* Subsystem = AFGBuildableSubsystem::Get(Tube->GetWorld());
        auto* OldStart = TubeEnd(Tube, 0);
        auto* OldEnd = TubeEnd(Tube, 1);
        const FRoute Route(Tube);
        if (!Subsystem || !OldStart || !OldEnd || !Route.Spline)
        {
            return {};
        }

        UFGPipeConnectionComponentBase* FloorStart = nullptr;
        UFGPipeConnectionComponentBase* FloorEnd = nullptr;
        float FirstCut = Offset;
        float SecondCut = Offset;
        if (Floor)
        {
            FloorStart = Floor->GetConnection0();
            FloorEnd = Floor->GetConnection1();
            if (!FloorStart || !FloorEnd || FloorStart->GetConnection() || FloorEnd->GetConnection())
            {
                return {};
            }
            FirstCut = Route.ClosestOffset(FloorStart->GetConnectorLocation());
            SecondCut = Route.ClosestOffset(FloorEnd->GetConnectorLocation());
            if (FirstCut > SecondCut)
            {
                Swap(FirstCut, SecondCut);
                Swap(FloorStart, FloorEnd);
            }
            if (FirstCut < MinimumSegment || SecondCut > Route.Length - MinimumSegment)
            {
                return {};
            }
        }

        TArray<FSplinePointData> Left, Right;
        FSplineUtils::SplitSplineAtDistance(Route.Spline, FirstCut, Left, Right);
        if (Floor)
        {
            TArray<FSplinePointData> Discarded;
            Right.Reset();
            FSplineUtils::SplitSplineAtDistance(Route.Spline, SecondCut, Discarded, Right);
        }
        if (Left.Num() < 2 || Right.Num() < 2)
        {
            return {};
        }

        const FTransform LeftTransform = Route.Spline->GetComponentTransform();
        FTransform RightTransform = LeftTransform;
        RightTransform.SetLocation(Route.At(SecondCut));
        if (Floor)
        {
            Left.Last().Location = LeftTransform.InverseTransformPosition(FloorStart->GetConnectorLocation());
            Right[0].Location = RightTransform.InverseTransformPosition(FloorEnd->GetConnectorLocation());
            Left.Last().ArriveTangent = LeftTransform.InverseTransformVectorNoScale(-FloorStart->GetConnectorNormal()) *
                Left.Last().ArriveTangent.Size();
            Right[0].LeaveTangent = RightTransform.InverseTransformVectorNoScale(FloorEnd->GetConnectorNormal()) *
                Right[0].LeaveTangent.Size();
        }

        const auto SpawnSection = [&](const FTransform& Transform, TArray<FSplinePointData>& Points)
        {
            auto* Section = Cast<AFGBuildablePipeHyper>(Subsystem->BeginSpawnBuildable(Tube->GetClass(), Transform));
            if (Section)
            {
                Section->SetBuiltWithRecipe(Tube->GetBuiltWithRecipe());
                Section->GetCustomizationData_Native() = Tube->GetCustomizationData_Native();
                Section->SetBuildEffectInstigator(Player);
                *Section->GetMutableSplinePointData() = MoveTemp(Points);
                Section->FinishSpawning(Transform);
            }
            return Section;
        };

        auto* First = SpawnSection(LeftTransform, Left);
        auto* Second = SpawnSection(RightTransform, Right);
        auto* FirstStart = IsValid(First) ? TubeEnd(First, 0) : nullptr;
        auto* FirstEnd = IsValid(First) ? TubeEnd(First, 1) : nullptr;
        auto* SecondStart = IsValid(Second) ? TubeEnd(Second, 0) : nullptr;
        auto* SecondEnd = IsValid(Second) ? TubeEnd(Second, 1) : nullptr;
        if (!FirstStart || !FirstEnd || !SecondStart || !SecondEnd ||
            !First->GetSplineComponent() || !Second->GetSplineComponent() ||
            First->GetSplineComponent()->GetSplineLength() >= Route.Length ||
            Second->GetSplineComponent()->GetSplineLength() >= Route.Length ||
            FirstStart->GetConnection() || FirstEnd->GetConnection() ||
            SecondStart->GetConnection() || SecondEnd->GetConnection())
        {
            if (IsValid(First))
            {
                First->Destroy();
            }
            if (IsValid(Second))
            {
                Second->Destroy();
            }
            return {};
        }

        auto* OuterStart = OldStart->GetConnection();
        auto* OuterEnd = OldEnd->GetConnection();
        OldStart->ClearConnection();
        OldEnd->ClearConnection();
        if (OuterStart)
        {
            FirstStart->SetConnection(OuterStart == OldEnd ? SecondEnd : OuterStart);
        }
        if (OuterEnd && OuterEnd != OldStart)
        {
            SecondEnd->SetConnection(OuterEnd);
        }
        if (Floor)
        {
            FirstEnd->SetConnection(FloorStart);
            SecondStart->SetConnection(FloorEnd);
        }
        else
        {
            FirstEnd->SetConnection(SecondStart);
        }
        Tube->Destroy();
        return {First, Second};
    }

    TArray<AFGBuildable*> SplitSplineRoute(AFGBuildable* Buildable, float Offset, AFGCharacterPlayer* Player)
    {
        if (auto* Belt = Cast<AFGBuildableConveyorBelt>(Buildable))
        {
            return TArray<AFGBuildable*>(AFGBuildableConveyorBelt::Split(Belt, Offset, true));
        }
        if (auto* Tube = Cast<AFGBuildablePipeHyper>(Buildable))
        {
            return SplitHypertube(Tube, Offset, Player);
        }
        return TArray<AFGBuildable*>(
            AFGBuildablePipeline::Split(CastChecked<AFGBuildablePipeline>(Buildable), Offset, true, Player));
    }

    TArray<AFGBuildable*> SplitRoute(const FRoute& Route, float Offset, AFGCharacterPlayer* Player,
        AFGBuildable* Hole, const FCrossing& Crossing)
    {
        // At wall holes the tube ends join directly, as they do when snapped by hand.
        if (Route.bHypertube && Crossing.bFloor)
        {
            auto* Floor = Cast<AFGBuildablePassthroughPipeHyper>(Hole);
            return Floor ? SplitHypertube(CastChecked<AFGBuildablePipeHyper>(Route.Buildable), Offset, Player, Floor)
                : TArray<AFGBuildable*>{};
        }
        if (Route.Lift)
        {
            const float SignedOffset = FMath::CopySign(Offset, Route.Lift->GetTopTransform().GetTranslation().Z);
            const FPendingLiftFloor Pending{Route.Lift, Route.Lift->GetClass(),
                Cast<AFGBuildablePassthrough>(Hole), Crossing.Center};
            const TGuardValue<const FPendingLiftFloor*> PendingGuard(PendingLiftFloor, &Pending);
            const auto Parts = AFGBuildableConveyorLift::Split(Route.Lift, SignedOffset);
            return TArray<AFGBuildable*>(Parts);
        }
        return SplitSplineRoute(Route.Buildable, Offset, Player);
    }

    void SetFloorReference(AFGBuildable* Segment, int32 Index, AFGBuildablePassthrough* Hole, bool bRefresh = true)
    {
        // The native lift and pipe classes serialize their passthrough references but expose no setter.
        auto* Array = FindFProperty<FArrayProperty>(Segment->GetClass(), TEXT("mSnappedPassthroughs"));
        auto* Element = Array ? CastField<FObjectPropertyBase>(Array->Inner) : nullptr;
        if (!Element || !Hole->IsA(Element->PropertyClass))
        {
            return;
        }
        FScriptArrayHelper Values(Array, Array->ContainerPtrToValuePtr<void>(Segment));
        if (Values.Num() < 2)
        {
            Values.Resize(2);
        }
        if (Element->GetObjectPropertyValue(Values.GetRawPtr(Index)) == Hole)
        {
            return;
        }
        Element->SetObjectPropertyValue(Values.GetRawPtr(Index), Hole);
        if (bRefresh)
        {
            if (UFunction* Update = Segment->FindFunction(TEXT("OnRep_SnappedPassthroughs")))
            {
                Segment->ProcessEvent(Update, nullptr);
            }
            Segment->ForceNetUpdate();
        }
    }

    void SeedLiftFloorReference(AFGBuildableConveyorLift* Lift)
    {
        if (!PendingLiftFloor || !PendingLiftFloor->Hole || Lift == PendingLiftFloor->Original ||
            Lift->GetClass() != PendingLiftFloor->LiftClass)
        {
            return;
        }

        const FVector& Center = PendingLiftFloor->CrossingCenter;
        if (FVector::DistSquared(Lift->GetActorLocation(), Center) <= FMath::Square(MatchDistance))
        {
            SetFloorReference(Lift, 0, PendingLiftFloor->Hole, false);
        }
        else if (FVector::DistSquared(Lift->GetActorTransform().TransformPosition(Lift->GetTopTransform().GetLocation()),
            Center) <= FMath::Square(MatchDistance))
        {
            SetFloorReference(Lift, 1, PendingLiftFloor->Hole, false);
        }
    }

    void RebuildSplitLiftShaft(const AFGBuildableConveyorLift* Lift, TArray<FInstanceData>& Instances)
    {
        using ELiftMeshMode = EFGBuildableConveyorLiftMeshDisplayMode;
        constexpr double SeamOverlap = 0.5;
        const auto* MeshData = Lift->GetConveyorLiftSparesData();
        const UStaticMesh* MidMesh = MeshData ? MeshData->mMidMesh.Get() : Lift->mMidMesh.Get();
        const UStaticMesh* HalfMidMesh = MeshData ? MeshData->mHalfMidMesh.Get() : Lift->mHalfMidMesh.Get();
        const UStaticMesh* TopMesh = MeshData ? MeshData->mTopMesh.Get() : Lift->mTopMesh.Get();
        const UStaticMesh* BottomMesh = MeshData ? MeshData->mBottomMesh.Get() : Lift->mBottomMesh.Get();
        if (!MidMesh)
        {
            return;
        }

        const auto IsShaft = [MidMesh, HalfMidMesh](const FInstanceData& Instance)
        {
            const UStaticMesh* Mesh = Instance.StaticMesh.Get();
            return Mesh && (Mesh == MidMesh || Mesh == HalfMidMesh);
        };
        const auto* Prototype = Instances.FindByPredicate([MidMesh](const FInstanceData& Instance)
        {
            return Instance.StaticMesh == MidMesh;
        });
        if (!Prototype)
        {
            Prototype = Instances.FindByPredicate(IsShaft);
        }
        if (!Prototype || FMath::Abs(Prototype->RelativeTransform.GetRotation().GetAxisZ().Z) < 0.999)
        {
            return;
        }

        const auto* ShaftData = Prototype->StaticMesh->GetRenderData();
        if (!ShaftData)
        {
            return;
        }
        const double SectionLength = ShaftData->Bounds.GetBox().TransformBy(Prototype->RelativeTransform).GetSize().Z;
        if (SectionLength <= 1)
        {
            return;
        }

        // Orient the measurements from the actor origin toward the other lift end.
        const double EndZ = Lift->GetTopTransform().GetTranslation().Z;
        const double Length = FMath::Abs(EndZ);
        const double Direction = FMath::CopySign(1.0, EndZ);
        const FTransform& Transform = Lift->GetActorTransform();
        const auto Holes = const_cast<AFGBuildableConveyorLift*>(Lift)->GetSnappedPassthroughs();
        const ELiftMeshMode Modes[] = {Lift->mInputMeshDisplayMode, Lift->mOutputMeshDisplayMode};
        TOptional<double> FloorFaces[2];
        for (int32 Index = 0; Index < UE_ARRAY_COUNT(Modes); ++Index)
        {
            const auto* Hole = Holes.IsValidIndex(Index) ? Holes[Index] : nullptr;
            if (!IsValid(Hole) || Modes[Index] != ELiftMeshMode::MDM_Empty)
            {
                continue;
            }

            const double Inward = Index == 0 ? Direction : -Direction;
            const FVector Face = Hole->GetActorLocation() +
                Transform.GetUnitAxis(EAxis::Z) * (Inward * Hole->GetSnappedBuildingThickness() / 2);
            FloorFaces[Index] = Transform.InverseTransformPosition(Face).Z * Direction;
        }
        if (!FloorFaces[0].IsSet() && !FloorFaces[1].IsSet())
        {
            return;
        }

        double Start = FloorFaces[0].Get(0.0);
        double End = FloorFaces[1].Get(Length);
        for (const FInstanceData& Instance : Instances)
        {
            const UStaticMesh* Mesh = Instance.StaticMesh.Get();
            if (!Mesh || (Mesh != TopMesh && Mesh != BottomMesh) || !Mesh->GetRenderData())
            {
                continue;
            }

            const FBox Bounds = Mesh->GetRenderData()->Bounds.GetBox().TransformBy(Instance.RelativeTransform);
            if (Instance.RelativeTransform.GetTranslation().Z * Direction < Length / 2)
            {
                if (!FloorFaces[0].IsSet())
                {
                    Start = Direction > 0 ? Bounds.Max.Z : -Bounds.Min.Z;
                }
            }
            else if (!FloorFaces[1].IsSet())
            {
                End = Direction > 0 ? Bounds.Min.Z : -Bounds.Max.Z;
            }
        }
        if (!(End - Start > SeamOverlap) || !(Start >= -SectionLength && End <= Length + SectionLength))
        {
            UE_CLOG(bLogNewLiftMesh, LogAutomaticHoles, Verbose,
                TEXT("Split lift [%s] shaft endpoints do not form a valid span (%.1f to %.1f cm)."),
                *Lift->GetName(), Start, End);
            return;
        }

        // Tile the complete interval. A mesh touching the hole can still be separated from the next shaft piece.
        TArray<FInstanceData> Shaft;
        for (double Cursor = Start; Cursor < End;)
        {
            const double Next = FMath::Min(Cursor + SectionLength, End);
            FInstanceData Section = *Prototype;
            FVector Scale = Section.RelativeTransform.GetScale3D();
            Scale.Z *= (Next - Cursor + SeamOverlap) / SectionLength;
            Section.RelativeTransform.SetScale3D(Scale);
            const FBox Bounds = ShaftData->Bounds.GetBox().TransformBy(Section.RelativeTransform);
            const double LeadingEdge = Direction > 0 ? Bounds.Min.Z : Bounds.Max.Z;
            Section.RelativeTransform.AddToTranslation(FVector(0, 0, Cursor * Direction - LeadingEdge));
            Shaft.Add(MoveTemp(Section));
            Cursor = Next;
        }

        Instances.RemoveAll(IsShaft);
        Instances.Append(MoveTemp(Shaft));
        UE_CLOG(bLogNewLiftMesh, LogAutomaticHoles, Verbose,
            TEXT("Rebuilt a %.1f cm continuous shaft for split lift [%s]."), End - Start, *Lift->GetName());
    }
    template<typename TConnection>
    void AttachHole(AFGBuildable* Hole, AFGBuildable* FirstSegment, AFGBuildable* SecondSegment,
        TConnection* First, TConnection* Second, bool bFirstIsFront, int32 FirstIndex, int32 SecondIndex)
    {
        if (auto* Floor = Cast<AFGBuildablePassthrough>(Hole))
        {
            Floor->SetTopSnappedConnection(bFirstIsFront ? First : Second);
            Floor->SetBottomSnappedConnection(bFirstIsFront ? Second : First);
            SetFloorReference(FirstSegment, FirstIndex, Floor);
            SetFloorReference(SecondSegment, SecondIndex, Floor);
        }
        else if (auto* Wall = Cast<AFGBuildableWallPassthrough>(Hole))
        {
            Wall->SetConnection(bFirstIsFront ? 0 : 1, First);
            Wall->SetConnection(bFirstIsFront ? 1 : 0, Second);
        }

        if (!First->GetConnection() && !Second->GetConnection())
        {
            First->SetConnection(Second);
        }
    }

    void AttachSplit(AFGBuildable* Hole, const FCrossing& Crossing, AFGBuildable* First, AFGBuildable* Second)
    {
        const FVector HoleNormal = Crossing.bFloor ? Hole->GetActorUpVector() : Hole->GetActorForwardVector();
        const bool bFirstIsFront = First->IsA<AFGBuildableConveyorLift>()
            ? First->GetActorLocation().Z > Crossing.Center.Z
            : FVector::DotProduct(Crossing.Entry.ImpactNormal, HoleNormal) > 0;
        if (auto* Pipe = Cast<AFGBuildablePipeline>(First))
        {
            auto* Other = CastChecked<AFGBuildablePipeline>(Second);
            AttachHole(Hole, First, Second, Pipe->GetPipeConnection1(), Other->GetPipeConnection0(), bFirstIsFront, 1, 0);
        }
        else
        {
            auto* Conveyor = CastChecked<AFGBuildableConveyorBase>(First);
            auto* Other = CastChecked<AFGBuildableConveyorBase>(Second);
            AttachHole(Hole, First, Second, Conveyor->GetConnection1(), Other->GetConnection0(), bFirstIsFront, 1, 0);
        }
    }

    void RepairSavedLiftChains(AFGBuildableSubsystem* Subsystem)
    {
        using ELiftMeshMode = EFGBuildableConveyorLiftMeshDisplayMode;
        TSet<AFGConveyorChainActor*> StaleChains;
        TMap<int32, AFGBuildableConveyorLift*> AffectedGroups;
        for (TActorIterator<AFGBuildableConveyorLift> It(Subsystem->GetWorld()); It; ++It)
        {
            auto* Lift = *It;
            auto* Chain = Lift->GetConveyorChainActor();
            const int32 Bucket = Lift->GetConveyorBucketID();
            if (Bucket == INDEX_NONE ||
                (Lift->mInputMeshDisplayMode != ELiftMeshMode::MDM_Empty &&
                    Lift->mOutputMeshDisplayMode != ELiftMeshMode::MDM_Empty))
            {
                continue;
            }

            auto* Output = Lift->GetConnection1();
            auto* Input = Output->GetConnection();
            auto* Next = Input ? Cast<AFGBuildableConveyorLift>(Input->GetOwner()) : nullptr;
            if (!IsValid(Next) || Input->GetConnection() != Output || Next->GetConveyorBucketID() != Bucket)
            {
                continue;
            }
            auto* NextChain = Next->GetConveyorChainActor();
            if (IsValid(Chain) && NextChain == Chain)
            {
                continue;
            }

            const auto NextHoles = Next->GetSnappedPassthroughs();
            for (auto* Hole : Lift->GetSnappedPassthroughs())
            {
                if (IsValid(Hole) && NextHoles.Contains(Hole))
                {
                    AffectedGroups.Add(Bucket, Lift);
                    if (IsValid(Chain))
                    {
                        StaleChains.Add(Chain);
                    }
                    if (IsValid(NextChain))
                    {
                        StaleChains.Add(NextChain);
                    }
                    break;
                }
            }
        }
        for (auto* Chain : StaleChains)
        {
            if (IsValid(Chain))
            {
                Subsystem->ForceDestroyChainActor(Chain);
            }
        }
        // Removing the stale chain clears its tick bucket's chain pointer. Register
        // the conveyors again so the native factory tick actually builds a replacement.
        for (const auto& Group : AffectedGroups)
        {
            Subsystem->SplitConveyorGroupFromAttachment(Group.Value);
        }
        UE_CLOG(!AffectedGroups.IsEmpty(), LogAutomaticHoles, Display,
            TEXT("Re-registered %d saved lift conveyor group(s) after reverting %d stale chain(s)."),
            AffectedGroups.Num(), StaleChains.Num());
    }

    TArray<FCrossing> RouteCrossings(const FRoute& Route, float Limit, bool bStartFloor, bool bEndFloor)
    {
        if (Route.bLift)
        {
            return PlanLiftCrossings(Route.Actor->GetWorld(), Route.At(0), Route.At(Route.Length), Route.Actor,
                Limit, bStartFloor, bEndFloor);
        }
        auto Crossings = FindCrossings(Route);
        if (Route.bBelt)
        {
            // Check the opening height too, where a raised wall can miss the belt's spline.
            for (const FCrossing& Raised : FindCrossings(Route, true))
            {
                if (!Crossings.ContainsByPredicate([&Raised](const FCrossing& Existing)
                    { return FMath::IsNearlyEqual(Existing.Offset, Raised.Offset, MatchDistance); }))
                {
                    Crossings.Add(Raised);
                }
            }
            Crossings.Sort([](const FCrossing& Left, const FCrossing& Right) { return Left.Offset < Right.Offset; });
        }
        return Crossings;
    }

    TOptional<float> CrossingOffset(const FRoute& Route, const FCrossing& Crossing)
    {
        if (Route.Length < 2 * MinimumSegment)
        {
            return {};
        }
        const float Offset = Route.ClosestOffset(Crossing.Center);
        if (Offset < MinimumSegment || Offset > Route.Length - MinimumSegment ||
            FVector::DistSquared(Route.At(Offset), Crossing.Center) > FMath::Square(MatchDistance))
        {
            return {};
        }
        return Offset;
    }

    float DirectSplitOffset(float Length, float Limit, bool bStartFloor, bool bEndFloor)
    {
        return Limit >= 2 * MinimumSplineEnd && Length > Limit && !(bStartFloor && bEndFloor)
            ? FMath::Min(Limit - MatchDistance, Length - MinimumSplineEnd) : 0;
    }

    struct FRoutePricing
    {
        const AFGConveyorLiftHologram* Lift;
        const AFGPipelineHologram* Pipe;
        const AFGConveyorBeltHologram* Belt;

        explicit FRoutePricing(const AFGHologram* Hologram)
            : Lift(Cast<AFGConveyorLiftHologram>(Hologram)), Pipe(Cast<AFGPipelineHologram>(Hologram)),
              Belt(Cast<AFGConveyorBeltHologram>(Hologram))
        {
        }

        bool IsSupported() const { return Lift || Pipe || Belt; }

        const USplineComponent* Spline() const
        {
            return Pipe ? FAutomaticHolesPipeAccess::Spline(Pipe) : Belt ? FAutomaticHolesBeltAccess::Spline(Belt) : nullptr;
        }

        bool HasFloorHole(int32 End) const
        {
            return Lift ? FAutomaticHolesLiftAccess::HasFloorHole(Lift, End)
                : Pipe && FAutomaticHolesPipeAccess::HasFloorHole(Pipe, End);
        }

        float Limit() const
        {
            return Lift ? FAutomaticHolesLiftAccess::MaximumHeight(Lift)
                : Pipe ? FAutomaticHolesPipeAccess::MaximumLength(Pipe)
                : Belt->GetMaxSplineLength();
        }

        float CostLength() const
        {
            return Lift ? FAutomaticHolesLiftAccess::CostLength(Lift)
                : Pipe ? FAutomaticHolesPipeAccess::CostLength(Pipe) : FAutomaticHolesBeltAccess::CostLength(Belt);
        }
    };

    struct FPreviewSection
    {
        FRoute Route;
        bool bStartFloor;
        bool bEndFloor;
    };

    USplineComponent* MakeSectionSpline(const USplineComponent* Source, const TArray<FSplinePointData>& Points,
        const FTransform& Transform)
    {
        auto* Section = NewObject<USplineComponent>();
        Section->SetWorldTransform(Transform);
        Section->ReparamStepsPerSegment = Source->ReparamStepsPerSegment;
        Section->ClearSplinePoints(false);
        for (const auto& Point : Points)
        {
            Section->AddSplinePointFromData(Point, ESplineCoordinateSpace::Local, false);
        }
        Section->UpdateSpline();
        return Section;
    }

    bool SplitPreview(TArray<FPreviewSection>& Sections, int32 Index, float Offset, bool bFloor)
    {
        const auto Original = Sections[Index];
        FPreviewSection First{Original.Route, Original.bStartFloor, bFloor};
        FPreviewSection Second{Original.Route, bFloor, Original.bEndFloor};
        if (Original.Route.Spline)
        {
            TArray<FSplinePointData> Left, Right;
            FSplineUtils::SplitSplineAtDistance(Original.Route.Spline, Offset, Left, Right);
            if (Left.Num() < 2 || Right.Num() < 2)
            {
                return false;
            }
            const FTransform& SourceTransform = Original.Route.Spline->GetComponentTransform();
            FTransform RightTransform = SourceTransform;
            // The native split returns right-hand points relative to the cut.
            RightTransform.SetLocation(Original.Route.At(Offset));
            First.Route.Spline = MakeSectionSpline(Original.Route.Spline, Left, SourceTransform);
            Second.Route.Spline = MakeSectionSpline(Original.Route.Spline, Right, RightTransform);
            First.Route.Length = First.Route.Spline->GetSplineLength();
            Second.Route.Length = Second.Route.Spline->GetSplineLength();
        }
        else
        {
            First.Route.Length = Offset;
            Second.Route.Length -= Offset;
            Second.Route.LiftStart += Offset;
        }
        Sections[Index] = First;
        Sections.Insert(Second, Index + 1);
        return true;
    }

    int32 PreviewRouteMultiplier(const AFGHologram* Hologram, const FRoutePricing& Pricing, FPlacementCost& Quote)
    {
        const FRoute Route(Hologram, Pricing.Spline());
        const bool bStartFloor = Pricing.HasFloorHole(0);
        const bool bEndFloor = Pricing.HasFloorHole(1);
        const float Limit = Pricing.Limit();
        auto* Player = GetBuilder(Hologram);
        TArray<FPreviewSection> Sections{{Route, bStartFloor, bEndFloor}};
        for (const FCrossing& Crossing : RouteCrossings(Route, Limit, bStartFloor, bEndFloor))
        {
            for (int32 Index = 0; Index < Sections.Num(); ++Index)
            {
                const auto Offset = CrossingOffset(Sections[Index].Route, Crossing);
                if (!Offset)
                {
                    continue;
                }
                TArray<FItemAmount> Cost;
                if (Crossing.bLiftJoin)
                {
                    const auto Recipe = FindLiftJoin(Route, Crossing);
                    if (!Recipe)
                    {
                        break;
                    }
                    Cost = LiftJoinCost(Route.Actor->GetWorld(), Recipe);
                }
                else
                {
                    auto* Hole = PrepareHole(Route, Crossing, Player);
                    if (!Hole)
                    {
                        break;
                    }
                    Cost = Hole->GetCost(true);
                    Hole->Destroy();
                }
                if (SplitPreview(Sections, Index, *Offset, Crossing.bFloor))
                {
                    Quote.Fittings.Append(Cost);
                    // Price each extra slot with the first fitting recipe in its group of up to ten.
                    if (Quote.PlannedFittings % FittingsPerExtra == 0)
                    {
                        Quote.Fittings.Append(Cost);
                    }
                    ++Quote.PlannedFittings;
                }
                break;
            }
        }
        if (Quote.PlannedFittings == 0)
        {
            return Hologram->GetBaseCostMultiplier();
        }
        if (Route.Spline)
        {
            for (int32 Index = 0; Index < Sections.Num(); ++Index)
            {
                const auto& Section = Sections[Index];
                const float Offset = DirectSplitOffset(Section.Route.Length, Limit, Section.bStartFloor, Section.bEndFloor);
                if (Offset > 0)
                {
                    SplitPreview(Sections, Index, Offset, false);
                }
            }
        }
        const float CostLength = Pricing.CostLength();
        int32 Multiplier = 0;
        for (const auto& Section : Sections)
        {
            Multiplier += AFGBuildable::GetCostMultiplierForLength(Section.Route.Length, CostLength);
        }
        return Multiplier;
    }

    FPlacementCost QuoteRoute(const AFGHologram* Hologram, const FRoutePricing& Pricing)
    {
        const auto* Spline = Pricing.Spline();
        const FTransform& Transform = Spline ? Spline->GetComponentTransform() : Hologram->GetActorTransform();
        const FVector LiftEndpoint = Pricing.Lift ? FAutomaticHolesLiftAccess::Endpoint(Pricing.Lift) : FVector::ZeroVector;
        const float Length = Spline ? Spline->GetSplineLength() : Pricing.Lift->GetHeight();
        const float LengthLimit = Pricing.Limit();
        const bool bStartFloor = Pricing.HasFloorHole(0);
        const bool bEndFloor = Pricing.HasFloorHole(1);
        const auto Recipe = Hologram->GetRecipe();
        const double Now = FPlatformTime::Seconds();
        if (!FinalPlacement && CachedRouteQuote)
        {
            const auto& Quote = *CachedRouteQuote;
            if (Quote.Hologram.Get() == Hologram && Quote.Recipe.Get() == Recipe.Get() &&
                Quote.ExpiresAt > Now && Quote.Length == Length && Quote.LengthLimit == LengthLimit &&
                Quote.bStartFloor == bStartFloor && Quote.bEndFloor == bEndFloor &&
                Quote.Transform.Equals(Transform, 0.0) && Quote.LiftEndpoint == LiftEndpoint &&
                (!Spline || Quote.SplinePoints == Spline->GetSplinePointsPosition().Points))
            {
                return Quote.Cost;
            }
        }

        FPlacementCost Cost;
        const int32 Multiplier = PreviewRouteMultiplier(Hologram, Pricing, Cost);
        AppendCost(Cost.Sections, Hologram->GetBaseCost(), Multiplier);
        if (!FinalPlacement)
        {
            auto& Quote = CachedRouteQuote.Emplace();
            Quote.Hologram = Hologram;
            Quote.Recipe = Recipe.Get();
            if (Spline)
            {
                Quote.SplinePoints = Spline->GetSplinePointsPosition().Points;
            }
            Quote.Transform = Transform;
            Quote.LiftEndpoint = LiftEndpoint;
            Quote.Length = Length;
            Quote.LengthLimit = LengthLimit;
            Quote.bStartFloor = bStartFloor;
            Quote.bEndFloor = bEndFloor;
            // Moving obstacles and recipe unlocks can change a quote without a buildable event.
            Quote.ExpiresAt = FPlatformTime::Seconds() + 0.25;
            Quote.Cost = Cost;
        }
        return Cost;
    }

    FPlacementCost QuoteWithSupports(const AFGHologram* Hologram, const FRoutePricing& Pricing)
    {
        auto Cost = QuoteRoute(Hologram, Pricing);
        Cost.Supports = NativeSupportCost(Hologram);
        UFGInventoryLibrary::ConsolidateItemsAmount(Cost.Sections);
        UFGInventoryLibrary::ConsolidateItemsAmount(Cost.Fittings);
        UFGInventoryLibrary::ConsolidateItemsAmount(Cost.Supports);
        return Cost;
    }

    void CapCost(TArray<FItemAmount>& Actual, const TArray<FItemAmount>& Quoted)
    {
        UFGInventoryLibrary::ConsolidateItemsAmount(Actual);
        for (FItemAmount& Item : Actual)
        {
            const auto* Limit = Quoted.FindByPredicate([&Item](const FItemAmount& QuoteItem)
            {
                return QuoteItem.ItemClass == Item.ItemClass;
            });
            Item.Amount = Limit ? FMath::Min(Item.Amount, Limit->Amount) : 0;
        }
        Actual.RemoveAll([](const FItemAmount& Item) { return Item.Amount <= 0; });
    }

    void AddHoles(FRoutePurchase& Purchase, AFGCharacterPlayer* Player, uint64 LogId)
    {
        auto* Buildable = Purchase.Route;
        if (!IsValid(Buildable) || !IsValid(Player))
        {
            return;
        }
        const float VanillaLengthLimit = Purchase.LengthLimit;
        const FRoute Original(Buildable);
        const UClass* RouteClass = Buildable->GetClass();
        auto* OriginalLift = Original.Lift;
        auto* OriginalPipe = Cast<AFGBuildablePipeline>(Buildable);
        auto* OriginalTube = Cast<AFGBuildablePipeHyper>(Buildable);
        const bool bSplitLongSpline = Original.Spline && VanillaLengthLimit >= 2 * MinimumSplineEnd;
        const auto EndHoles = OriginalLift ? OriginalLift->GetSnappedPassthroughs()
            : OriginalPipe ? OriginalPipe->GetSnappedPassthroughs() : TArray<AFGBuildablePassthrough*>{};
        const bool bStartFloor = OriginalTube ? HasTubeFloorHole(OriginalTube, 0) : EndHoles.IsValidIndex(0) && EndHoles[0];
        const bool bEndFloor = OriginalTube ? HasTubeFloorHole(OriginalTube, 1) : EndHoles.IsValidIndex(1) && EndHoles[1];
        const TGuardValue<bool> MeshLogGuard(bLogNewLiftMesh, Original.Lift != nullptr);
        const auto Crossings = RouteCrossings(Original, VanillaLengthLimit, bStartFloor, bEndFloor);
        TArray<FItemAmount> SupportCost = MoveTemp(Purchase.SupportCost);
        if (LogId)
        {
            UE_LOG(LogAutomaticHolesCost, Display, TEXT("build id=%llu new_supports=%d cost=[%s]"),
                LogId, Purchase.NewSupportCount, *FormatCost(SupportCost));
        }
        TArray<AFGBuildable*> Segments{Buildable};
        TArray<FPlacedHole> PlacedHoles;
        for (const FCrossing& Crossing : Crossings)
        {
            for (int32 Index = 0; Index < Segments.Num(); ++Index)
            {
                if (!IsValid(Segments[Index]))
                {
                    continue;
                }

                const FRoute Route(Segments[Index]);
                const auto Offset = CrossingOffset(Route, Crossing);
                if (!Offset)
                {
                    continue;
                }

                TArray<FItemAmount> Cost;
                auto* Hole = Crossing.bLiftJoin
                    ? BuildLiftJoin(Route, Crossing, Player, Cost) : BuildHole(Route, Crossing, Player, Cost);
                if (!Hole && Crossing.bLiftJoin)
                {
                    UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not place a required lift join at %.0f cm."), Crossing.Offset);
                }
                if (Hole)
                {
                    const TArray<AFGBuildable*> Parts = SplitRoute(Route, *Offset, Player, Hole, Crossing);
                    if (Parts.Num() == 2 && IsValid(Parts[0]) && IsValid(Parts[1]))
                    {
                        Segments[Index] = Parts[0];
                        Segments.Insert(Parts[1], Index + 1);
                        PlacedHoles.Insert(FPlacedHole{Hole, Crossing}, Index);
                        if (LogId)
                        {
                            UE_LOG(LogAutomaticHolesCost, Display, TEXT("build id=%llu fitting=%s cost=[%s]"),
                                LogId, *GetNameSafe(Hole->GetClass()), *FormatCost(Cost));
                        }
                    }
                    else
                    {
                        UE_LOG(LogAutomaticHoles, Warning,
                            TEXT("Native split of [%s] at %.0f cm did not produce two valid segments."),
                            *RouteClass->GetName(), Crossing.Offset);
                        Hole->Destroy();
                    }
                }
                break;
            }
        }

        // A pipe bounded by two floor holes can span the full distance between them.
        // Cut other oversized spline spans with direct connections.
        int32 DirectSplits = 0;
        if (bSplitLongSpline)
        {
            for (int32 Index = 0; Index < Segments.Num(); ++Index)
            {
                const FRoute Route(Segments[Index]);
                const bool bStartsAtFloor = Index == 0
                    ? bStartFloor
                    : PlacedHoles[Index - 1].Buildable && PlacedHoles[Index - 1].Crossing.bFloor;
                const bool bEndsAtFloor = Index == Segments.Num() - 1
                    ? bEndFloor
                    : PlacedHoles[Index].Buildable && PlacedHoles[Index].Crossing.bFloor;
                const float Offset = DirectSplitOffset(Route.Length, VanillaLengthLimit, bStartsAtFloor, bEndsAtFloor);
                if (Offset == 0)
                {
                    continue;
                }
                const auto Parts = SplitSplineRoute(Segments[Index], Offset, Player);
                if (Parts.Num() == 2 && IsValid(Parts[0]) && IsValid(Parts[1]))
                {
                    Segments[Index] = Parts[0];
                    Segments.Insert(Parts[1], Index + 1);
                    PlacedHoles.Insert(FPlacedHole{}, Index);
                    ++DirectSplits;
                }
                else
                {
                    UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not split a %.0f cm route at %.0f cm."),
                        Route.Length, Offset);
                }
            }
        }

        // A later split can replace a segment bordering a hole we already placed.
        // Attach to the final segments once all splits have finished.
        auto* LiftSubsystem = Original.Lift && !PlacedHoles.IsEmpty()
            ? AFGBuildableSubsystem::Get(Player->GetWorld()) : nullptr;
        TArray<AFGBuildableConveyorBase*> LiftsToRegister;
        if (LiftSubsystem)
        {
            // Split registers the replacement lifts before their inner connections exist.
            // Remove their old tick groups before wiring them, then register the finished route.
            for (auto* Segment : Segments)
            {
                auto* Lift = CastChecked<AFGBuildableConveyorLift>(Segment);
                if (Lift->GetConveyorBucketID() != INDEX_NONE)
                {
                    LiftSubsystem->RemoveConveyor(Lift);
                    Lift->SetConveyorBucketID(INDEX_NONE);
                    LiftsToRegister.Add(Lift);
                }
            }
        }
        for (int32 Index = 0; Index < PlacedHoles.Num(); ++Index)
        {
            const FPlacedHole& Hole = PlacedHoles[Index];
            if (Hole.Buildable && !OriginalTube)
            {
                AttachSplit(Hole.Buildable, Hole.Crossing, Segments[Index], Segments[Index + 1]);
            }
        }
        for (auto* Lift : LiftsToRegister)
        {
            LiftSubsystem->AddConveyor(Lift);
        }
        const int32 PlacedFittings = PlacedHoles.Num() - DirectSplits;
        auto* Inventory = Player->GetInventory();
        if (Inventory && !Inventory->GetNoBuildCost())
        {
            TArray<FItemAmount> SectionCost;
            for (auto* Segment : Segments)
            {
                const float Length = FRoute(Segment).Length;
                TArray<FItemAmount> Cost;
                if (Segment == Buildable)
                {
                    Cost = Purchase.UnsplitCost;
                }
                else
                {
                    AppendCost(Cost, Purchase.BaseCost,
                        AFGBuildable::GetCostMultiplierForLength(Length, Purchase.CostLength));
                }
                if (LogId)
                {
                    UE_LOG(LogAutomaticHolesCost, Display, TEXT("build id=%llu section=%s length_cm=%.2f cost=[%s]"),
                        LogId, *GetNameSafe(Segment->GetClass()), Length, *FormatCost(Cost));
                }
                SectionCost.Append(Cost);
            }

            const auto& Quote = Purchase.ApprovedCost;
            if (Quote.PlannedFittings == 0)
            {
                SectionCost = MoveTemp(Purchase.UnsplitCost);
            }
            // Keep the finished route and absorb section and support costs above the approved quote.
            CapCost(SectionCost, Quote.Sections);
            CapCost(SupportCost, Quote.Supports);
            SectionCost.Append(SupportCost);
            if (PlacedFittings > 0)
            {
                SectionCost.Append(Quote.Fittings);
            }
            UFGInventoryLibrary::ConsolidateItemsAmount(SectionCost);
            auto* Storage = AFGCentralStorageSubsystem::Get(Player->GetWorld());
            for (FItemAmount& Item : SectionCost)
            {
                const int32 Available = Inventory->GetNumItems(Item.ItemClass) +
                    (Storage ? Storage->GetNumItemsFromCentralStorage(Item.ItemClass) : 0);
                Item.Amount = FMath::Min(Item.Amount, Available);
            }
            SectionCost.RemoveAll([](const FItemAmount& Item) { return Item.Amount <= 0; });
            if (LogId)
            {
                UE_LOG(LogAutomaticHolesCost, Display,
                    TEXT("build id=%llu planned_fittings=%d placed_fittings=%d fitting_quote=[%s] final_cost=[%s]"),
                    LogId, Quote.PlannedFittings, PlacedFittings, *FormatCost(Quote.Fittings), *FormatCost(SectionCost));
            }

            const auto* PlayerState = Player->GetPlayerState<AFGPlayerState>();
            const bool bInventoryFirst = PlayerState && PlayerState->GetTakeFromInventoryBeforeCentralStorage();
            for (const FItemAmount& Item : SectionCost)
            {
                UFGInventoryLibrary::GrabItemsFromInventoryAndCentralStorage(
                    Inventory, Storage, bInventoryFirst, Item.ItemClass, Item.Amount);
            }
        }
        if (!Crossings.IsEmpty() || DirectSplits > 0)
        {
            UE_LOG(LogAutomaticHoles, Log,
                TEXT("Shift build [%s] checked %.0f cm, placed %d of %d planned hole(s), and made %d direct join(s)."),
                *RouteClass->GetName(), Original.Length, PlacedFittings, Crossings.Num(), DirectSplits);
        }
        else
        {
            UE_LOG(LogAutomaticHoles, Verbose, TEXT("Shift build [%s] checked %.0f cm with no planned holes or direct joins."),
                *RouteClass->GetName(), Original.Length);
        }
    }
}

class FAutomaticHolesModule final : public IModuleInterface
{
public:
    void StartupModule() override
    {
#if !WITH_EDITOR && !UE_SERVER
        FactoryTickHook = SUBSCRIBE_METHOD(AFGBuildableSubsystem::TickFactory,
            [this](auto&, AFGBuildableSubsystem* Subsystem, float, ELevelTick TickType)
        {
            if (TickType == LEVELTICK_All && Subsystem->HasAuthority() &&
                Subsystem->GetWorld()->HasBegunPlay() && RepairedSubsystem.Get() != Subsystem)
            {
                RepairedSubsystem = Subsystem;
                RepairSavedLiftChains(Subsystem);
            }
        });
        FinalPlacementHook = SUBSCRIBE_METHOD_VIRTUAL(UFGBuildGunStateBuild::Server_ConstructHologram_Implementation,
            GetMutableDefault<UFGBuildGunStateBuild>(),
            [](auto& Scope, UFGBuildGunStateBuild* State, FNetConstructionID ID, FConstructHologramMessage Message)
        {
            CachedRouteQuote.Reset();
            FFinalPlacement Placement;
            const TGuardValue<FFinalPlacement*> Guard(FinalPlacement, &Placement);
            Scope(State, ID, MoveTemp(Message));
        });
        BuildableAddedHook = SUBSCRIBE_METHOD(AFGBuildableSubsystem::AddBuildable,
            [](auto&, AFGBuildableSubsystem*, AFGBuildable* Buildable)
        {
            if (Buildable && !Buildable->GetIsLightweightTemporary())
            {
                CachedRouteQuote.Reset();
            }
        });
        BuildableRemovedHook = SUBSCRIBE_METHOD(AFGBuildableSubsystem::RemoveBuildable,
            [](auto&, AFGBuildableSubsystem*, AFGBuildable* Buildable)
        {
            if (Buildable && !Buildable->GetIsLightweightTemporary())
            {
                CachedRouteQuote.Reset();
            }
        });
        LightweightAddedHook = SUBSCRIBE_METHOD(AFGLightweightBuildableSubsystem::AddFromBuildableInstanceData,
            [](auto&, AFGLightweightBuildableSubsystem*, TSubclassOf<AFGBuildable>, FRuntimeBuildableInstanceData&,
                bool, int32, uint16, AActor*, int32)
        {
            CachedRouteQuote.Reset();
        });
        LightweightRemovedHook = SUBSCRIBE_METHOD(AFGLightweightBuildableSubsystem::RemoveByInstanceIndex,
            [](auto&, AFGLightweightBuildableSubsystem*, TSubclassOf<AFGBuildable>, int32)
        {
            CachedRouteQuote.Reset();
        });
        PurchaseHook = SUBSCRIBE_METHOD(UFGBuildGunStateBuild::InternalConstructHologram,
            [](auto& Scope, UFGBuildGunStateBuild* State, FNetConstructionID ID)
        {
            auto* Hologram = State->GetHologram();
            auto* Player = Hologram ? GetBuilder(Hologram) : nullptr;
            const FInventoryCostLog Log(TEXT("build"), Player);
            const FRoutePricing Pricing(Hologram);
            const bool bShift = Pricing.IsSupported() && CanExtendRoute(Hologram);
            if (Log.Id)
            {
                UE_LOG(LogAutomaticHolesCost, Display, TEXT("build id=%llu recipe=%s shift=%d native_unsplit_quote=[%s]"),
                    Log.Id, *GetNameSafe(Hologram->GetRecipe().Get()), bShift, *FormatCost(Hologram->GetCost(true)));
            }
            if (!bShift)
            {
                if (Log.Id)
                {
                    Scope(State, ID);
                }
                return;
            }

            auto* Inventory = Player ? Player->GetInventory() : nullptr;
            if (!Inventory)
            {
                return;
            }

            FRoutePurchase Purchase{Hologram};
            if (!Inventory->GetNoBuildCost())
            {
                Purchase.ApprovedCost = FinalPlacement && FinalPlacement->Hologram == Hologram
                    ? MoveTemp(FinalPlacement->Quote) : QuoteWithSupports(Hologram, Pricing);
            }
            Purchase.BaseCost = Hologram->GetBaseCost();
            Purchase.UnsplitCost = Hologram->GetCost(false);
            Purchase.CostLength = Pricing.CostLength();
            Purchase.LengthLimit = Pricing.Limit();
            {
                const TGuardValue<FRoutePurchase*> Guard(RoutePurchase, &Purchase);
                Scope(State, ID);
            }
            // Native construction has recorded the route and its supports. Settle once from the
            // finished pieces, without buying the temporary route or crediting any replaced pieces.
            if (Purchase.bNativeChargeDeferred || Inventory->GetNoBuildCost())
            {
                AddHoles(Purchase, Player, Log.Id);
            }
        });
        ConstructHook = SUBSCRIBE_METHOD_AFTER(AFGBuildableHologram::ConstructInstance,
            [](AFGBuildable* Buildable, AFGBuildableHologram* Hologram, const FTransform&,
                TArray<AActor*>&, FNetConstructionID, int32)
        {
            if (!RoutePurchase || !IsValid(Buildable) || !Buildable->HasAuthority())
            {
                return;
            }
            if (Hologram == RoutePurchase->Hologram && !Buildable->GetBlueprintProxy())
            {
                RoutePurchase->Route = Buildable;
                return;
            }
            for (auto* Parent = Hologram->GetParentHologram(); Parent; Parent = Parent->GetParentHologram())
            {
                if (Parent == RoutePurchase->Hologram)
                {
                    ++RoutePurchase->NewSupportCount;
                    RoutePurchase->SupportCost.Append(Hologram->GetCost(false));
                    return;
                }
            }
        });
        LiftHeightHook = FAutomaticHolesLiftAccess::HookHeight(
            [](auto& Scope, AFGConveyorLiftHologram* Lift, const FHitResult& Hit, FRotator Rotation)
        {
            if (CanExtendRoute(Lift) && FAutomaticHolesLiftAccess::IsAimingEndpoint(Lift))
            {
                TGuardValue<float> HeightGuard(FAutomaticHolesLiftAccess::MaximumHeight(Lift), ExtendedBuildRange);
                Scope(Lift, Hit, Rotation);
            }
        });
        RouteScrollHook = SUBSCRIBE_METHOD_EXPLICIT_VIRTUAL(FPlayerInputKey, APlayerController::InputKey,
            GetMutableDefault<APlayerController>(),
            [](auto& Scope, APlayerController* Controller, const FInputKeyEventArgs& Input)
        {
            const bool bWheelAxis = Input.Key == EKeys::MouseWheelAxis;
            if ((!bWheelAxis && Input.Key != EKeys::MouseScrollUp && Input.Key != EKeys::MouseScrollDown) ||
                !IsBuildModifierHeld(Controller) || Controller->IsPaused() ||
                Controller->ShouldShowMouseCursor())
            {
                return;
            }

            const auto* Player = Cast<AFGCharacterPlayer>(Controller->GetPawn());
            auto* Gun = Player && Player->IsBuildGunEquipped() ? Player->GetBuildGun() : nullptr;
            const auto* State = Gun ? Cast<UFGBuildGunStateBuild>(Gun->GetCurrentState()) : nullptr;
            auto* Hologram = State ? State->GetHologram() : nullptr;
            if (!IsLocalRoutePlacement(Hologram) || Hologram->IsHologramLocked() || Hologram->IsDisabled())
            {
                return;
            }
            auto* Lift = Cast<AFGConveyorLiftHologram>(Hologram);
            const bool bCanScroll = Lift ? FAutomaticHolesLiftAccess::IsAimingEndpoint(Lift)
                : Hologram->IsA<AFGConveyorBeltHologram>() || Hologram->IsA<AFGPipelineHologram>();
            if (!bCanScroll)
            {
                return;
            }

            // The wheel sends button press/release and an axis value. Handle the scroll once from the axis.
            if (bWheelAxis && Input.Event == IE_Axis && Input.AmountDepressed != 0.0f)
            {
                const int32 Notches = FMath::Max(1, FMath::RoundToInt(FMath::Abs(Input.AmountDepressed)));
                const int32 Delta = Input.AmountDepressed > 0.0f ? Notches : -Notches;
                if (Lift)
                {
                    Lift->AFGHologram::ScrollRotate(Delta, 0);
                }
                else
                {
                    // Keep the stock Build Gun dispatch for belt and pipe placement steps.
                    Gun->Scroll(Delta);
                }
            }
            Scope.Override(true);
        });
        // The stock preview mesh builders also cap the length of the rendered spline.
        const auto ExtendPipeSpline = [](auto& Scope, AFGPipelineHologram* Pipe)
        {
            if (IsLocalRoutePlacement(Pipe) &&
                (IsBuildModifierHeld(GetBuilder(Pipe)) ||
                    (FAutomaticHolesPipeAccess::HasFloorHole(Pipe, 0) && FAutomaticHolesPipeAccess::HasFloorHole(Pipe, 1))))
            {
                const TGuardValue<float> LengthGuard(FAutomaticHolesPipeAccess::MaximumLength(Pipe), ExtendedBuildRange);
                Scope(Pipe);
            }
        };
        PipeValidationHook = FAutomaticHolesPipeAccess::HookValidation(ExtendPipeSpline);
        PipePreviewHook = FAutomaticHolesPipeAccess::HookPreview(ExtendPipeSpline);

        const auto ExtendBeltSpline = [](auto& Scope, AFGConveyorBeltHologram* Belt)
        {
            if (CanExtendRoute(Belt))
            {
                const TGuardValue<float> LengthGuard(FAutomaticHolesBeltAccess::MaximumLength(Belt), ExtendedBuildRange);
                Scope(Belt);
            }
        };
        BeltValidationHook = FAutomaticHolesBeltAccess::HookValidation(ExtendBeltSpline);
        BeltPreviewHook = FAutomaticHolesBeltAccess::HookPreview(ExtendBeltSpline);
        AimRangeHook = SUBSCRIBE_METHOD_VIRTUAL(UFGBuildGunStateBuild::GetBuildGunRangeOverride_Implementation,
            GetMutableDefault<UFGBuildGunStateBuild>(), [](auto& Scope, UFGBuildGunStateBuild* State)
        {
            auto* Hologram = State->GetHologram();
            if (!IsLocalRoutePlacement(Hologram))
            {
                return;
            }
            const bool bShiftHeld = IsBuildModifierHeld(GetBuilder(Hologram));
            if (const auto* Lift = Cast<AFGConveyorLiftHologram>(Hologram);
                Lift && bShiftHeld && FAutomaticHolesLiftAccess::IsAimingEndpoint(Lift))
            {
                Scope.Override(ExtendedBuildRange);
            }
            auto* Pipe = Cast<AFGPipelineHologram>(Hologram);
            if (auto* Spline = Cast<AFGSplineHologram>(Hologram);
                Spline && ((Pipe && FAutomaticHolesPipeAccess::HasFloorHole(Pipe, 0)) ||
                    (bShiftHeld && (Pipe || Hologram->IsA<AFGConveyorBeltHologram>()))))
            {
                const auto Step = Spline->GetCurrentBuildStep();
                if (Step == ESplineHologramBuildStep::SHBS_PlacePoleOrSnapEnding ||
                    Step == ESplineHologramBuildStep::SHBS_AdjustPole)
                {
                    Scope.Override(ExtendedBuildRange);
                }
            }
        });
        PlacementCostHook = SUBSCRIBE_METHOD(AFGHologram::ValidatePlacementAndCost,
            [](auto& Scope, AFGHologram* Hologram, UFGInventoryComponent* Inventory)
        {
            const FRoutePricing Pricing(Hologram);
            const bool bShift = Pricing.IsSupported() && CanExtendRoute(Hologram);
            if (Pricing.Lift && IsExtendedLift(Pricing.Lift->GetHeight(), Pricing.Limit()))
            {
                if (!bShift)
                {
                    if (!Hologram->GetUpgradedActor() && !(Pricing.HasFloorHole(0) && Pricing.HasFloorHole(1)))
                    {
                        Hologram->AddConstructDisqualifier(UFGCDConveyorTooLong::StaticClass());
                    }
                    return;
                }
                if (!GetLiftJoinRecipe(Hologram->GetWorld()))
                {
                    Hologram->AddConstructDisqualifier(UFGCDInvalidPlacement::StaticClass());
                }
            }
            if (bShift)
            {
                const TGuardValue<const AFGHologram*> Guard(PricingHologram, Hologram);
                Scope(Hologram, Inventory);
                if (LogBuildCosts())
                {
                    TArray<TSubclassOf<UFGConstructDisqualifier>> Reasons;
                    Hologram->GetConstructDisqualifiers(Reasons);
                    const FString Names = FString::JoinBy(Reasons, TEXT(", "),
                        [](TSubclassOf<UFGConstructDisqualifier> Reason) { return GetNameSafe(Reason.Get()); });
                    FString Line = FString::Printf(TEXT("recipe=%s allowed=%d reasons=[%s]"),
                        *GetNameSafe(Hologram->GetRecipe().Get()), Hologram->CanConstruct(), *Names);
                    static FString Previous;
                    if (Line != Previous)
                    {
                        UE_LOG(LogAutomaticHolesCost, Display, TEXT("shift_validation %s"), *Line);
                        Previous = MoveTemp(Line);
                    }
                }
            }
        });
        CostDisplayHook = SUBSCRIBE_METHOD(UFGBuildGunStateBuild::GetHologramCost,
            [](auto& Scope, const UFGBuildGunStateBuild* State)
        {
            auto* Hologram = State->GetHologram();
            const bool bPriceShift = FRoutePricing(Hologram).IsSupported() && CanExtendRoute(Hologram);
            if (!bPriceShift)
            {
                CachedRouteQuote.Reset();
            }
            if (bPriceShift || (LogBuildCosts() && Hologram))
            {
                const TGuardValue<const AFGHologram*> Guard(PricingHologram, bPriceShift ? Hologram : nullptr);
                const auto Cost = Scope(State);
                if (LogBuildCosts())
                {
                    FString Line = FString::Printf(TEXT("recipe=%s shift=%d cost=[%s]"),
                        *GetNameSafe(Hologram->GetRecipe().Get()), IsBuildModifierHeld(GetBuilder(Hologram)), *FormatCost(Cost));
                    static FString Previous;
                    if (Line != Previous)
                    {
                        UE_LOG(LogAutomaticHolesCost, Display, TEXT("hud %s"), *Line);
                        Previous = MoveTemp(Line);
                    }
                }
            }
        });
        if (LogBuildCosts())
        {
            DismantleCostHook = SUBSCRIBE_METHOD_VIRTUAL(UFGBuildGunStateDismantle::Server_DismantleActors_Implementation,
                GetMutableDefault<UFGBuildGunStateDismantle>(),
                [](auto& Scope, UFGBuildGunStateDismantle* State, const TArray<AActor*>& Actors,
                    const TArray<FDismantleLightweightBundle>& Bundles)
            {
                auto* Gun = State->GetBuildGun();
                const FInventoryCostLog Log(TEXT("dismantle"), Gun ? Gun->GetInstigatorCharacter() : nullptr);
                for (const auto* Actor : Actors)
                {
                    if (Actor)
                    {
                        UE_LOG(LogAutomaticHolesCost, Display, TEXT("dismantle id=%llu selected=%s"),
                            Log.Id, *GetNameSafe(Actor->GetClass()));
                    }
                }
                for (const auto& Bundle : Bundles)
                {
                    UE_LOG(LogAutomaticHolesCost, Display, TEXT("dismantle id=%llu selected=%s instances=%d"),
                        Log.Id, *GetNameSafe(Bundle.BuildableClass.Get()), Bundle.RemovalIndices.Num());
                }
                const TGuardValue<uint64> Guard(DismantleLogId, Log.Id);
                Scope(State, Actors, Bundles);
            });
            OverflowHook = SUBSCRIBE_METHOD(FDismantleHelpers::DropRefundOnGround,
                [](auto& Scope, AActor* Actor, const FVector& Location, const TArray<FInventoryStack>& Refund,
                    AFGCharacterPlayer* Player)
            {
                if (DismantleLogId && !bLoggingOverflow)
                {
                    LogOverflow(Refund);
                    const TGuardValue<bool> Guard(bLoggingOverflow, true);
                    Scope(Actor, Location, Refund, Player);
                }
            });
            LightweightOverflowHook = SUBSCRIBE_METHOD(FDismantleHelpers::DropRefundOnGroundNoActor,
                [](auto& Scope, UWorld* World, const FVector& Location, AActor* Ignore,
                    const TArray<FInventoryStack>& Refund, AFGCharacterPlayer* Player)
            {
                if (DismantleLogId && !bLoggingOverflow)
                {
                    LogOverflow(Refund);
                    const TGuardValue<bool> Guard(bLoggingOverflow, true);
                    Scope(World, Location, Ignore, Refund, Player);
                }
            });
        }
        RouteCostHook = SUBSCRIBE_METHOD_VIRTUAL(AFGHologram::GetCost, GetMutableDefault<AFGBuildableHologram>(),
            [](auto& Scope, const AFGHologram* Hologram, bool bIncludeChildren)
        {
            const bool bDeferPurchase = RoutePurchase && RoutePurchase->Route &&
                Hologram == RoutePurchase->Hologram && bIncludeChildren;
            if (Hologram == ValidatingHole || bDeferPurchase)
            {
                // The native call must construct the return array before SML can replace it.
                Scope(Hologram, bIncludeChildren);
                if (bDeferPurchase)
                {
                    RoutePurchase->bNativeChargeDeferred = true;
                }
                Scope.Override(TArray<FItemAmount>{});
                return;
            }
            if (Hologram != PricingHologram || !bIncludeChildren || Hologram->IsDisabled())
            {
                return;
            }
            const FRoutePricing Pricing(Hologram);
            const auto* Spline = Pricing.Spline();
            if (!Pricing.IsSupported() || (!Pricing.Lift && (!Spline || Spline->GetNumberOfSplinePoints() < 2)))
            {
                return;
            }
            Scope(Hologram, bIncludeChildren);
            auto Quote = QuoteWithSupports(Hologram, Pricing);
            TArray<FItemAmount> Cost = Quote.Sections;
            Cost.Append(Quote.Fittings);
            Cost.Append(Quote.Supports);
            if (FinalPlacement)
            {
                FinalPlacement->Hologram = Hologram;
                FinalPlacement->Quote = MoveTemp(Quote);
            }
            UFGInventoryLibrary::ConsolidateItemsAmount(Cost);
            Scope.Override(Cost);
        });
        ClearanceHook = SUBSCRIBE_METHOD_VIRTUAL(AFGHologram::ShouldIgnoreClearanceCheckForActor,
            GetMutableDefault<AFGBuildableHologram>(), [](auto& Scope, const AFGHologram* Hologram, AActor* Actor)
        {
            if (Hologram == ValidatingHole &&
                (Actor == RouteToIgnore || AreCoLocatedSolidWalls(WallLayerToIgnore, Actor)))
            {
                Scope.Override(true);
            }
        });
        // Native buildable setup calls this interface dispatcher with the owning UObject.
        LiftMeshHook = SUBSCRIBE_METHOD(IAbstractInstanceInterface::Execute_GetActorLightweightInstanceData,
            [](auto& Scope, const UObject* Owner)
        {
            const auto* Lift = Cast<AFGBuildableConveyorLift>(Owner);
            using ELiftMeshMode = EFGBuildableConveyorLiftMeshDisplayMode;
            if (Lift && (Lift->mInputMeshDisplayMode == ELiftMeshMode::MDM_Empty ||
                Lift->mOutputMeshDisplayMode == ELiftMeshMode::MDM_Empty))
            {
                SeedLiftFloorReference(const_cast<AFGBuildableConveyorLift*>(Lift));
                auto Instances = Scope(Owner);
                RebuildSplitLiftShaft(Lift, Instances);
                Scope.Override(Instances);
            }
        });
#endif
    }

    void ShutdownModule() override
    {
#if !WITH_EDITOR && !UE_SERVER
        UNSUBSCRIBE_METHOD(AFGBuildableSubsystem::TickFactory, FactoryTickHook);
        UNSUBSCRIBE_METHOD(UFGBuildGunStateBuild::InternalConstructHologram, PurchaseHook);
        UNSUBSCRIBE_METHOD(UFGBuildGunStateBuild::Server_ConstructHologram_Implementation, FinalPlacementHook);
        UNSUBSCRIBE_METHOD(AFGBuildableSubsystem::AddBuildable, BuildableAddedHook);
        UNSUBSCRIBE_METHOD(AFGBuildableSubsystem::RemoveBuildable, BuildableRemovedHook);
        UNSUBSCRIBE_METHOD(AFGLightweightBuildableSubsystem::AddFromBuildableInstanceData, LightweightAddedHook);
        UNSUBSCRIBE_METHOD(AFGLightweightBuildableSubsystem::RemoveByInstanceIndex, LightweightRemovedHook);
        CachedRouteQuote.Reset();
        UNSUBSCRIBE_METHOD(AFGBuildableHologram::ConstructInstance, ConstructHook);
        FAutomaticHolesLiftAccess::UnhookHeight(LiftHeightHook);
        UNSUBSCRIBE_METHOD_EXPLICIT(FPlayerInputKey, APlayerController::InputKey, RouteScrollHook);
        FAutomaticHolesPipeAccess::UnhookValidation(PipeValidationHook);
        FAutomaticHolesPipeAccess::UnhookPreview(PipePreviewHook);
        FAutomaticHolesBeltAccess::UnhookValidation(BeltValidationHook);
        FAutomaticHolesBeltAccess::UnhookPreview(BeltPreviewHook);
        UNSUBSCRIBE_METHOD(UFGBuildGunStateBuild::GetBuildGunRangeOverride_Implementation, AimRangeHook);
        UNSUBSCRIBE_METHOD(AFGHologram::ValidatePlacementAndCost, PlacementCostHook);
        UNSUBSCRIBE_METHOD(UFGBuildGunStateBuild::GetHologramCost, CostDisplayHook);
        if (LogBuildCosts())
        {
            UNSUBSCRIBE_METHOD(UFGBuildGunStateDismantle::Server_DismantleActors_Implementation, DismantleCostHook);
            UNSUBSCRIBE_METHOD(FDismantleHelpers::DropRefundOnGround, OverflowHook);
            UNSUBSCRIBE_METHOD(FDismantleHelpers::DropRefundOnGroundNoActor, LightweightOverflowHook);
        }
        UNSUBSCRIBE_METHOD(AFGHologram::GetCost, RouteCostHook);
        UNSUBSCRIBE_METHOD(AFGHologram::ShouldIgnoreClearanceCheckForActor, ClearanceHook);
        UNSUBSCRIBE_METHOD(IAbstractInstanceInterface::Execute_GetActorLightweightInstanceData, LiftMeshHook);
#endif
    }

private:
    TWeakObjectPtr<AFGBuildableSubsystem> RepairedSubsystem;
    FDelegateHandle FactoryTickHook;
    FDelegateHandle PurchaseHook;
    FDelegateHandle FinalPlacementHook;
    FDelegateHandle BuildableAddedHook;
    FDelegateHandle BuildableRemovedHook;
    FDelegateHandle LightweightAddedHook;
    FDelegateHandle LightweightRemovedHook;
    FDelegateHandle ConstructHook;
    FDelegateHandle LiftHeightHook;
    FDelegateHandle RouteScrollHook;
    FDelegateHandle PipeValidationHook;
    FDelegateHandle PipePreviewHook;
    FDelegateHandle BeltValidationHook;
    FDelegateHandle BeltPreviewHook;
    FDelegateHandle AimRangeHook;
    FDelegateHandle PlacementCostHook;
    FDelegateHandle CostDisplayHook;
    FDelegateHandle DismantleCostHook;
    FDelegateHandle OverflowHook;
    FDelegateHandle LightweightOverflowHook;
    FDelegateHandle RouteCostHook;
    FDelegateHandle ClearanceHook;
    FDelegateHandle LiftMeshHook;
};

IMPLEMENT_MODULE(FAutomaticHolesModule, AutomaticHoles)
