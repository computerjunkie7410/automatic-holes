#include "AbstractInstanceInterface.h"
#include "AbstractInstanceManager.h"
#include "Buildables/FGBuildableConveyorBelt.h"
#include "Buildables/FGBuildableConveyorLift.h"
#include "Buildables/FGBuildableFoundation.h"
#include "Buildables/FGBuildablePassthrough.h"
#include "Buildables/FGBuildablePipeline.h"
#include "Buildables/FGBuildableWall.h"
#include "Buildables/FGBuildableWallPassthrough.h"
#include "Components/SplineComponent.h"
#include "Engine/OverlapResult.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Equipment/FGBuildGun.h"
#include "Equipment/FGBuildGunBuild.h"
#include "FGBuildableSubsystem.h"
#include "FGCentralStorageSubsystem.h"
#include "FGCharacterPlayer.h"
#include "FGFactoryConnectionComponent.h"
#include "FGInventoryComponent.h"
#include "FGInventoryLibrary.h"
#include "FGLightweightBuildableSubsystem.h"
#include "FGPipeConnectionComponent.h"
#include "FGPlayerState.h"
#include "FGRecipe.h"
#include "FGRecipeManager.h"
#include "FGConstructDisqualifier.h"
#include "GameFramework/PlayerController.h"
#include "Hologram/FGBuildableHologram.h"
#include "Hologram/FGConveyorBeltHologram.h"
#include "Hologram/FGConveyorLiftHologram.h"
#include "Hologram/FGPipelineHologram.h"
#include "Hologram/FGWallPassthroughHologram.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "InstanceData.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "Patching/NativeHookManager.h"
#include "StaticMeshResources.h"
#include "TimerManager.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogAutomaticHoles, Log, All);

class FAutomaticHolesLiftAccess
{
public:
    static float& MaximumHeight(AFGConveyorLiftHologram* Hologram) { return Hologram->mMaximumHeight; }
    static float MaximumHeight(const AFGConveyorLiftHologram* Hologram) { return Hologram->mMaximumHeight; }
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
    static float& MaximumLength(AFGPipelineHologram* Hologram) { return Hologram->mMaxSplineLength; }
    static bool HasFloorHole(const AFGPipelineHologram* Hologram, int32 Index)
    {
        const auto& Holes = Hologram->mSnappedPassthroughs;
        return Holes.IsValidIndex(Index) && Holes[Index];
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
    constexpr float JoinThickness = 100.0f;
    thread_local bool bIncludeExtendedLiftCost = false;

    AFGCharacterPlayer* GetBuilder(const AFGHologram* Hologram)
    {
        if (auto* Player = Cast<AFGCharacterPlayer>(Hologram->GetConstructionInstigator()))
        {
            return Player;
        }
        const auto* Gun = Cast<AFGBuildGun>(Hologram->GetOwner());
        return Gun ? Gun->GetInstigatorCharacter() : Cast<AFGCharacterPlayer>(Hologram->GetInstigator());
    }

    bool IsShiftHeld(const AFGCharacterPlayer* Player)
    {
        const auto* Controller = Player ? Cast<APlayerController>(Player->GetController()) : nullptr;
        return Controller && Controller->IsLocalController() && Controller->IsInputKeyDown(EKeys::LeftShift);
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
        return IsLocalRoutePlacement(Hologram) && IsShiftHeld(GetBuilder(Hologram));
    }

    bool IsExtendedLift(float Height, float Limit)
    {
        return Limit >= 2 * MinimumLiftEnd && Height > Limit + KINDA_SMALL_NUMBER;
    }

    struct FRoute
    {
        AFGBuildable* Buildable;
        const USplineComponent* Spline = nullptr;
        AFGBuildableConveyorLift* Lift = nullptr;
        float Length = 0;

        explicit FRoute(AFGBuildable* InBuildable) : Buildable(InBuildable)
        {
            if (const auto* Belt = Cast<AFGBuildableConveyorBelt>(Buildable))
            {
                Spline = Belt->GetSplineComponent();
            }
            else if (const auto* Pipe = Cast<AFGBuildablePipeline>(Buildable))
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

        FVector At(float Distance) const
        {
            if (Spline)
            {
                return Spline->GetLocationAtDistanceAlongSpline(Distance, ESplineCoordinateSpace::World);
            }
            // Use the shaft center through both upwards and downwards builds.
            return Lift->GetActorLocation() +
                FVector::UpVector * FMath::CopySign(Distance, Lift->GetTopTransform().GetTranslation().Z);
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

    TArray<FCrossing> FindLiftCrossings(UWorld* World, const FVector& Start, const FVector& End, const AActor* Lift)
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
            if (FMath::Abs(LocalPoint.X) >= Foundation->mDepth / 2 ||
                FMath::Abs(LocalPoint.Y) >= Foundation->mWidth / 2 || Foundation->mHeight <= 0)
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
            FHitResult Hit(Foundation, Overlap.GetComponent(), Face, FVector::UpVector);
            Hit.bBlockingHit = true;
            Hit.TraceStart = Face + FVector::UpVector * 10;
            Hit.TraceEnd = Center;
            Crossings.Add({Hit, Center, Offset, true});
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
            return !Route.Buildable->IsA<AFGBuildableConveyorBelt>() && !Floor->mIsFrame &&
                FMath::IsNearlyZero(Floor->mElevation) && FMath::Abs(Normal.Z) > 0.95 && Alignment > 0.7;
        }
        if (const auto* Wall = Cast<AFGBuildableWall>(Actor))
        {
            return !Route.Lift && FMath::IsNearlyZero(Wall->mAngularDepth) &&
                FMath::Abs(FVector::DotProduct(Wall->GetActorForwardVector(), Normal)) > 0.95 &&
                Alignment > MinimumWallAlignment;
        }
        return false;
    }

    TArray<FCrossing> FindCrossings(const FRoute& Route, bool bSampleBeltOpening = false)
    {
        TArray<FSurface> Entries, Exits;
        const bool bBelt = Route.Buildable->IsA<AFGBuildableConveyorBelt>();
        const FVector SampleOffset = bSampleBeltOpening
            ? FVector::UpVector * AFGBuildableConveyorBase::DEFAULT_CONVEYOR_HEIGHT : FVector::ZeroVector;
        FCollisionQueryParams Query(SCENE_QUERY_STAT(AutomaticHoles), false, Route.Buildable);
        UWorld* World = Route.Buildable->GetWorld();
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
            // The belt splits at the center of the wall. A face can be close to
            // an endpoint even when there is room for both resulting sections.
            const float FirstOffset = bBelt ? Offset : Entry.Offset;
            const float LastOffset = bBelt ? Offset : Exit->Offset;
            if (FirstOffset < MinimumSegment || LastOffset > Route.Length - MinimumSegment ||
                Crossings.ContainsByPredicate([Offset](const FCrossing& Other)
                {
                    return FMath::Abs(Other.Offset - Offset) < MatchDistance;
                }))
            {
                continue;
            }
            FCrossing Crossing{Entry.Hit, Route.At(Offset), Offset, bFloor};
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

    const TCHAR* HoleRecipe(const FCrossing& Crossing, bool bPipe)
    {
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

    AFGBuildable* BuildLiftJoin(const FRoute& Route, const FCrossing& Crossing, AFGCharacterPlayer* Player,
        UFGInventoryComponent* Inventory, AFGCentralStorageSubsystem* Storage, TArray<FItemAmount>& OutCost)
    {
        UWorld* World = Player->GetWorld();
        const auto Recipe = GetLiftJoinRecipe(World);
        if (!Recipe)
        {
            return nullptr;
        }
        const auto HoleClass = AFGBuildable::GetBuildableClassFromRecipe(Recipe);
        auto* Subsystem = AFGBuildableSubsystem::Get(World);
        if (!Subsystem || !HoleClass || !HoleClass->IsChildOf(AFGBuildablePassthrough::StaticClass()) ||
            HasHoleAt(World, HoleClass, Crossing.Center, true))
        {
            return nullptr;
        }

        if (!Inventory->GetNoBuildCost())
        {
            OutCost = UFGRecipe::GetIngredients(World, Recipe);
            for (const FItemAmount& Item : OutCost)
            {
                const int32 Available = Inventory->GetNumItems(Item.ItemClass) +
                    Storage->GetNumItemsFromCentralStorage(Item.ItemClass);
                if (Available < Item.Amount)
                {
                    return nullptr;
                }
            }
        }

        const FTransform Transform(Route.Buildable->GetActorRotation().Quaternion(), Crossing.Center);
        auto* Hole = Cast<AFGBuildablePassthrough>(Subsystem->BeginSpawnBuildable(HoleClass, Transform));
        if (Hole)
        {
            Hole->SetBuiltWithRecipe(Recipe);
            Hole->SetSnappedBuildingThickness_BeforeBeginPlay(JoinThickness);
            Hole->SetBuildEffectInstigator(Player);
            Hole->FinishSpawning(Transform);
        }
        return Hole;
    }

    bool HasHoleAt(UWorld* World, TSubclassOf<AFGBuildable> HoleClass, const FVector& Center, bool bFloor)
    {
        for (TActorIterator<AFGBuildable> Hole(World, HoleClass); Hole; ++Hole)
        {
            const FVector Difference = Hole->GetActorLocation() - Center;
            const auto* FloorHole = Cast<AFGBuildablePassthrough>(*Hole);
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
    const AFGBuildable* RouteToIgnore = nullptr;
    const AActor* WallLayerToIgnore = nullptr;

    AFGBuildable* BuildHole(const FRoute& Route, const FCrossing& Crossing, AFGCharacterPlayer* Player,
        UFGInventoryComponent* Inventory, TArray<FItemAmount>& OutCost)
    {
        UWorld* World = Player->GetWorld();
        const auto* Recipes = AFGRecipeManager::Get(World);
        auto Recipe = LoadClass<UFGRecipe>(nullptr, HoleRecipe(Crossing, Route.Buildable->IsA<AFGBuildablePipeline>()));
        if (!Recipes || !Recipe)
        {
            UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not resolve a vanilla hole recipe for %s at %.0f cm."),
                *GetNameSafe(Route.Buildable->GetClass()), Crossing.Offset);
            return nullptr;
        }
        if (!Recipes->IsRecipeAvailable(Recipe))
        {
            UE_LOG(LogAutomaticHoles, Verbose, TEXT("Hole recipe is locked [%s] at %.0f cm."),
                *Recipe->GetName(), Crossing.Offset);
            return nullptr;
        }

        // The conveyor wall frame sits one standard conveyor height above the belt spline.
        const bool bBeltWall = !Crossing.bFloor && Route.Buildable->IsA<AFGBuildableConveyorBelt>();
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
        AFGHologram* Hole = AFGHologram::SpawnHologramFromRecipe(Recipe, Player, PlacementHit.Location, Player);
        if (!Hole)
        {
            UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not spawn the vanilla hole hologram [%s] at %.0f cm."),
                *Recipe->GetName(), Crossing.Offset);
            return nullptr;
        }
        ON_SCOPE_EXIT { Hole->Destroy(); };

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
        const FVector PathAxis = bBeltWall ? Crossing.WallAxis.GetSafeNormal2D() : Crossing.WallAxis;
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
            const TGuardValue<const AFGBuildable*> RouteGuard(RouteToIgnore, Route.Buildable);
            const TGuardValue<const AActor*> WallGuard(WallLayerToIgnore,
                Crossing.bOverlappingWalls ? Crossing.Entry.GetActor() : nullptr);
            Hole->ValidatePlacementAndCost(Inventory);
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

        if (!Inventory->GetNoBuildCost())
        {
            OutCost = Hole->GetCost(true);
        }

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

    TArray<AFGBuildable*> SplitSplineRoute(AFGBuildable* Buildable, float Offset, AFGCharacterPlayer* Player)
    {
        if (auto* Belt = Cast<AFGBuildableConveyorBelt>(Buildable))
        {
            return TArray<AFGBuildable*>(AFGBuildableConveyorBelt::Split(Belt, Offset, true));
        }
        return TArray<AFGBuildable*>(
            AFGBuildablePipeline::Split(CastChecked<AFGBuildablePipeline>(Buildable), Offset, true, Player));
    }

    TArray<AFGBuildable*> SplitRoute(const FRoute& Route, float Offset, AFGCharacterPlayer* Player,
        AFGBuildable* Hole, const FCrossing& Crossing)
    {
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

    void AddHoles(AFGBuildable* Buildable, AFGCharacterPlayer* Player, float VanillaLengthLimit)
    {
        if (!IsValid(Buildable) || !IsValid(Player) || !Buildable->HasAuthority() || Buildable->GetBlueprintProxy())
        {
            return;
        }

        UFGInventoryComponent* Inventory = Player->GetInventory();
        AFGCentralStorageSubsystem* CentralStorage = AFGCentralStorageSubsystem::Get(Player->GetWorld());
        if (!Inventory || (!CentralStorage && !Inventory->GetNoBuildCost()))
        {
            UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not resolve the inventory for the automatic build."));
            return;
        }
        const auto* PlayerState = Player->GetPlayerState<AFGPlayerState>();
        const bool bInventoryFirst = PlayerState && PlayerState->GetTakeFromInventoryBeforeCentralStorage();

        const FRoute Original(Buildable);
        const UClass* RouteClass = Buildable->GetClass();
        const auto* OriginalPipe = Cast<AFGBuildablePipeline>(Buildable);
        const bool bSplitLongSpline = Original.Spline && VanillaLengthLimit >= 2 * MinimumSplineEnd;
        const auto PipeEndHoles = OriginalPipe ? OriginalPipe->GetSnappedPassthroughs()
            : TArray<AFGBuildablePassthrough*>{};
        const TGuardValue<bool> MeshLogGuard(bLogNewLiftMesh, Original.Lift != nullptr);
        TArray<FCrossing> Crossings;
        if (Original.Lift)
        {
            const auto Holes = Original.Lift->GetSnappedPassthroughs();
            Crossings = PlanLiftCrossings(Buildable->GetWorld(), Original.At(0), Original.At(Original.Length),
                Buildable, VanillaLengthLimit, Holes.IsValidIndex(0) && Holes[0], Holes.IsValidIndex(1) && Holes[1]);
        }
        else
        {
            Crossings = FindCrossings(Original);
            if (Buildable->IsA<AFGBuildableConveyorBelt>())
            {
                // Check the opening height too, where a raised wall can miss the belt's spline.
                for (const FCrossing& Raised : FindCrossings(Original, true))
                {
                    if (!Crossings.ContainsByPredicate([&Raised](const FCrossing& Existing)
                        { return FMath::IsNearlyEqual(Existing.Offset, Raised.Offset, MatchDistance); }))
                    {
                        Crossings.Add(Raised);
                    }
                }
                Crossings.Sort([](const FCrossing& Left, const FCrossing& Right) { return Left.Offset < Right.Offset; });
            }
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
                if (Route.Length < 2 * MinimumSegment)
                {
                    continue;
                }
                const float Offset = Route.ClosestOffset(Crossing.Center);
                if (Offset < MinimumSegment || Offset > Route.Length - MinimumSegment ||
                    FVector::DistSquared(Route.At(Offset), Crossing.Center) > FMath::Square(MatchDistance))
                {
                    continue;
                }

                TArray<FItemAmount> Cost;
                auto* Hole = Crossing.bLiftJoin
                    ? BuildLiftJoin(Route, Crossing, Player, Inventory, CentralStorage, Cost)
                    : BuildHole(Route, Crossing, Player, Inventory, Cost);
                if (!Hole && Crossing.bLiftJoin)
                {
                    UE_LOG(LogAutomaticHoles, Warning, TEXT("Could not place a required lift join at %.0f cm."), Crossing.Offset);
                }
                if (Hole)
                {
                    const TArray<AFGBuildable*> Parts = SplitRoute(Route, Offset, Player, Hole, Crossing);
                    if (Parts.Num() == 2 && IsValid(Parts[0]) && IsValid(Parts[1]))
                    {
                        Segments[Index] = Parts[0];
                        Segments.Insert(Parts[1], Index + 1);
                        PlacedHoles.Insert(FPlacedHole{Hole, Crossing}, Index);
                        for (const FItemAmount& Item : Cost)
                        {
                            UFGInventoryLibrary::GrabItemsFromInventoryAndCentralStorage(
                                Inventory, CentralStorage, bInventoryFirst, Item.ItemClass, Item.Amount);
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
                if (Route.Length <= VanillaLengthLimit)
                {
                    continue;
                }
                const bool bStartsAtFloor = Index == 0
                    ? PipeEndHoles.IsValidIndex(0) && PipeEndHoles[0]
                    : PlacedHoles[Index - 1].Buildable && PlacedHoles[Index - 1].Crossing.bFloor;
                const bool bEndsAtFloor = Index == Segments.Num() - 1
                    ? PipeEndHoles.IsValidIndex(1) && PipeEndHoles[1]
                    : PlacedHoles[Index].Buildable && PlacedHoles[Index].Crossing.bFloor;
                if (bStartsAtFloor && bEndsAtFloor)
                {
                    continue;
                }
                // Allow for spline reparameterization when the engine rebuilds each half.
                const float Offset = FMath::Min(VanillaLengthLimit - MatchDistance, Route.Length - MinimumSplineEnd);
                const auto Parts = SplitSplineRoute(Route.Buildable, Offset, Player);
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
            if (Hole.Buildable)
            {
                AttachSplit(Hole.Buildable, Hole.Crossing, Segments[Index], Segments[Index + 1]);
            }
        }
        for (auto* Lift : LiftsToRegister)
        {
            LiftSubsystem->AddConveyor(Lift);
        }
        if (!Crossings.IsEmpty() || DirectSplits > 0)
        {
            UE_LOG(LogAutomaticHoles, Log,
                TEXT("Shift build [%s] checked %.0f cm, placed %d of %d planned hole(s), and made %d direct join(s)."),
                *RouteClass->GetName(), Original.Length, PlacedHoles.Num() - DirectSplits, Crossings.Num(), DirectSplits);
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
        ConstructHook = SUBSCRIBE_METHOD_AFTER(AFGBuildableHologram::ConstructInstance,
            [](AFGBuildable* Buildable, AFGBuildableHologram* Hologram, const FTransform&,
                TArray<AActor*>&, FNetConstructionID, int32)
        {
            if (!Buildable || !Buildable->HasAuthority() || Hologram->GetParentHologram() ||
                Hologram->GetUpgradedActor() ||
                (!Buildable->IsA<AFGBuildableConveyorBelt>() && !Buildable->IsA<AFGBuildableConveyorLift>() &&
                    !Buildable->IsA<AFGBuildablePipeline>()))
            {
                return;
            }
            auto* Player = GetBuilder(Hologram);
            if (!IsShiftHeld(Player))
            {
                return;
            }

            // Let the Build Gun finish recording the original build before a native split replaces it.
            const auto* Lift = Cast<AFGConveyorLiftHologram>(Hologram);
            auto* Pipe = Cast<AFGPipelineHologram>(Hologram);
            const auto* Belt = Cast<AFGConveyorBeltHologram>(Hologram);
            const float VanillaLengthLimit = Lift ? FAutomaticHolesLiftAccess::MaximumHeight(Lift)
                : Pipe ? FAutomaticHolesPipeAccess::MaximumLength(Pipe) : Belt ? Belt->GetMaxSplineLength() : 0;
            Buildable->GetWorld()->GetTimerManager().SetTimerForNextTick(
                [Route = TWeakObjectPtr<AFGBuildable>(Buildable), Builder = TWeakObjectPtr<AFGCharacterPlayer>(Player),
                 VanillaLengthLimit]()
            {
                AddHoles(Route.Get(), Builder.Get(), VanillaLengthLimit);
            });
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
                !Controller->IsInputKeyDown(EKeys::LeftShift) || Controller->IsPaused() ||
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
                (IsShiftHeld(GetBuilder(Pipe)) ||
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
            const bool bShiftHeld = IsShiftHeld(GetBuilder(Hologram));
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
        LiftPlacementHook = SUBSCRIBE_METHOD(AFGHologram::ValidatePlacementAndCost,
            [](auto& Scope, AFGHologram* Hologram, UFGInventoryComponent* Inventory)
        {
            auto* Lift = Cast<AFGConveyorLiftHologram>(Hologram);
            if (!Lift || !IsExtendedLift(Lift->GetHeight(), FAutomaticHolesLiftAccess::MaximumHeight(Lift)))
            {
                return;
            }

            if (!CanExtendRoute(Lift))
            {
                if (!Lift->GetUpgradedActor() &&
                    !(FAutomaticHolesLiftAccess::HasFloorHole(Lift, 0) && FAutomaticHolesLiftAccess::HasFloorHole(Lift, 1)))
                {
                    Lift->AddConstructDisqualifier(UFGCDConveyorTooLong::StaticClass());
                }
                return;
            }
            else if (!GetLiftJoinRecipe(Lift->GetWorld()))
            {
                Lift->AddConstructDisqualifier(UFGCDInvalidPlacement::StaticClass());
            }
            const TGuardValue<bool> CostGuard(bIncludeExtendedLiftCost, true);
            Scope(Hologram, Inventory);
        });
        LiftCostDisplayHook = SUBSCRIBE_METHOD(UFGBuildGunStateBuild::GetHologramCost,
            [](auto& Scope, const UFGBuildGunStateBuild* State)
        {
            const auto* Lift = Cast<AFGConveyorLiftHologram>(State->GetHologram());
            if (Lift && CanExtendRoute(Lift) &&
                IsExtendedLift(Lift->GetHeight(), FAutomaticHolesLiftAccess::MaximumHeight(Lift)))
            {
                const TGuardValue<bool> CostGuard(bIncludeExtendedLiftCost, true);
                Scope(State);
            }
        });
        LiftCostHook = SUBSCRIBE_METHOD_VIRTUAL(AFGHologram::GetCost, GetMutableDefault<AFGConveyorLiftHologram>(),
            [](auto& Scope, const AFGHologram* Hologram, bool bIncludeChildren)
        {
            const auto* Lift = bIncludeExtendedLiftCost ? Cast<AFGConveyorLiftHologram>(Hologram) : nullptr;
            if (!Lift)
            {
                return;
            }
            UWorld* World = Lift->GetWorld();
            const int32 Count = PlanLiftCrossings(World, Lift->GetActorLocation(), FAutomaticHolesLiftAccess::Endpoint(Lift),
                Lift, FAutomaticHolesLiftAccess::MaximumHeight(Lift),
                FAutomaticHolesLiftAccess::HasFloorHole(Lift, 0), FAutomaticHolesLiftAccess::HasFloorHole(Lift, 1)).Num();
            if (Count == 0)
            {
                return;
            }
            const auto Recipe = GetLiftJoinRecipe(World);
            if (Recipe)
            {
                auto Cost = Scope(Hologram, bIncludeChildren);
                for (FItemAmount Item : UFGRecipe::GetIngredients(World, Recipe))
                {
                    Item.Amount *= Count;
                    Cost.Add(Item);
                }
                UFGInventoryLibrary::ConsolidateItemsAmount(Cost);
                Scope.Override(Cost);
            }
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
        UNSUBSCRIBE_METHOD(AFGBuildableHologram::ConstructInstance, ConstructHook);
        FAutomaticHolesLiftAccess::UnhookHeight(LiftHeightHook);
        UNSUBSCRIBE_METHOD_EXPLICIT(FPlayerInputKey, APlayerController::InputKey, RouteScrollHook);
        FAutomaticHolesPipeAccess::UnhookValidation(PipeValidationHook);
        FAutomaticHolesPipeAccess::UnhookPreview(PipePreviewHook);
        FAutomaticHolesBeltAccess::UnhookValidation(BeltValidationHook);
        FAutomaticHolesBeltAccess::UnhookPreview(BeltPreviewHook);
        UNSUBSCRIBE_METHOD(UFGBuildGunStateBuild::GetBuildGunRangeOverride_Implementation, AimRangeHook);
        UNSUBSCRIBE_METHOD(AFGHologram::ValidatePlacementAndCost, LiftPlacementHook);
        UNSUBSCRIBE_METHOD(UFGBuildGunStateBuild::GetHologramCost, LiftCostDisplayHook);
        UNSUBSCRIBE_METHOD(AFGHologram::GetCost, LiftCostHook);
        UNSUBSCRIBE_METHOD(AFGHologram::ShouldIgnoreClearanceCheckForActor, ClearanceHook);
        UNSUBSCRIBE_METHOD(IAbstractInstanceInterface::Execute_GetActorLightweightInstanceData, LiftMeshHook);
#endif
    }

private:
    TWeakObjectPtr<AFGBuildableSubsystem> RepairedSubsystem;
    FDelegateHandle FactoryTickHook;
    FDelegateHandle ConstructHook;
    FDelegateHandle LiftHeightHook;
    FDelegateHandle RouteScrollHook;
    FDelegateHandle PipeValidationHook;
    FDelegateHandle PipePreviewHook;
    FDelegateHandle BeltValidationHook;
    FDelegateHandle BeltPreviewHook;
    FDelegateHandle AimRangeHook;
    FDelegateHandle LiftPlacementHook;
    FDelegateHandle LiftCostDisplayHook;
    FDelegateHandle LiftCostHook;
    FDelegateHandle ClearanceHook;
    FDelegateHandle LiftMeshHook;
};

IMPLEMENT_MODULE(FAutomaticHolesModule, AutomaticHoles)
