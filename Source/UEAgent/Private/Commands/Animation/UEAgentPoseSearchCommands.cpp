// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"
#include "Commands/Animation/AnimAssetUtils.h"

#include "Animation/Skeleton.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"   // FArrayProperty / FScriptArrayHelper / FObjectPropertyBase — reflection resize of the private Channels TArray in remove_pose_search_channel_from_schema
#include "JsonObjectConverter.h"  // FJsonObjectConverter::JsonValueToUProperty (set_pose_search_schema_properties stages its keys)
#include "UObject/EnumProperty.h" // FEnumProperty (the JSON kind a staged key of an enum must hold)

// PoseSearch runtime + editor (POSESEARCH_API / POSESEARCHEDITOR_API).
// All asset types derive from UDataAsset; their channels/index APIs are
// declared in the Runtime module's public headers (see below). The async
// build manager (FAsyncPoseSearchDatabasesManagement) is editor-only.
#include "PoseSearch/PoseSearchSchema.h"
#include "PoseSearch/PoseSearchDerivedData.h"   // FAsyncPoseSearchDatabasesManagement + ERequestAsyncBuildFlag + EAsyncBuildIndexResult
#include "PoseSearch/PoseSearchDatabase.h"
#include "PoseSearch/PoseSearchFeatureChannel.h"
#include "PoseSearch/PoseSearchFeatureChannel_Pose.h"
#include "PoseSearch/PoseSearchFeatureChannel_Trajectory.h"
#include "PoseSearch/PoseSearchFeatureChannel_Position.h"
#include "PoseSearch/PoseSearchFeatureChannel_Velocity.h"
#include "PoseSearch/PoseSearchFeatureChannel_Heading.h"
#include "Animation/MirrorDataTable.h"   // UMirrorDataTable fully defined for FPoseSearchRoledSkeleton::MirrorDataTable->GetPathName()
// Runtime motion-matching inspection (get_pose_search_runtime_state / evaluate_pose_search_query).
#include "PoseSearch/PoseSearchLibrary.h"   // UPoseSearchLibrary::MotionMatch/FindPoseHistoryNode + FPoseSearchBlueprintResult/ContinuingProperties/FutureProperties
#include "Animation/TrajectoryTypes.h"      // FTransformTrajectory / FTransformTrajectorySample (Engine module) — read a live actor's MotionTrajectory by reflection
#include "Components/SkeletalMeshComponent.h"
#include "Animation/AnimInstance.h"
#include "GameFramework/Actor.h"            // AActor::GetComponents / FindComponentByClass
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "Engine/World.h"
#include "Engine/Engine.h"

#define LOCTEXT_NAMESPACE "UEAgentPoseSearchCommands"

/**
 * PoseSearch commands: authoring of UPoseSearchSchema and UPoseSearchDatabase assets for the PoseSearch plugin
 * (Runtime module POSESEARCH_API, Editor module POSESEARCHEDITOR_API), plus live motion-matching inspection of
 * a PIE actor.
 *
 * GOTCHA (Finalize is private): UPoseSearchSchema::Finalize() does not compile from external modules. It runs
 *   inside AddDefaultChannels(), or through Schema->PostEditChange(), whose editor-only override calls it; the
 *   commands that change a schema's channels or settings therefore call PostEditChange() after the edit.
 */
namespace UEAgentPoseSearchCommands
{

// MCP-DOMAIN: Animation

namespace
{
    static const TCHAR* kDefaultPackagePath = mcp_common::DefaultAssetFolder();
    static const TCHAR* kDefaultSkeletonPath = TEXT("/Engine/EngineMeshes/SkeletalCube_Skeleton");

    // Resolve the channel UClass* from the user-facing channel_type string.
    // Returns nullptr for unknown strings (caller decides error wording).
    UClass* ResolveChannelClass(const FString& ChannelType)
    {
        if (ChannelType == TEXT("Pose"))       { return UPoseSearchFeatureChannel_Pose::StaticClass(); }
        if (ChannelType == TEXT("Trajectory")) { return UPoseSearchFeatureChannel_Trajectory::StaticClass(); }
        if (ChannelType == TEXT("Position"))   { return UPoseSearchFeatureChannel_Position::StaticClass(); }
        if (ChannelType == TEXT("Velocity"))   { return UPoseSearchFeatureChannel_Velocity::StaticClass(); }
        if (ChannelType == TEXT("Heading"))    { return UPoseSearchFeatureChannel_Heading::StaticClass(); }
        return nullptr;
    }

    // The channels the schema was GIVEN (its private Channels UPROPERTY, read by reflection), finalized or not.
    // GetChannels() is FinalizedChannels, which Finalize() leaves EMPTY when any channel fails -- e.g. the default
    // Pose channel on a skeleton without its foot bones -- so a lookup there misses channels the schema has.
    TArray<UPoseSearchFeatureChannel*> PoseSearch_SourceChannels(UPoseSearchSchema* Schema)
    {
        TArray<UPoseSearchFeatureChannel*> Out;
        FArrayProperty* ChannelsProp = Schema ? FindFProperty<FArrayProperty>(UPoseSearchSchema::StaticClass(), TEXT("Channels")) : nullptr;
        const FObjectPropertyBase* InnerObjProp = ChannelsProp ? CastField<FObjectPropertyBase>(ChannelsProp->Inner) : nullptr;
        if (!InnerObjProp)
        {
            return Out;
        }
        FScriptArrayHelper Helper(ChannelsProp, ChannelsProp->ContainerPtrToValuePtr<void>(Schema));
        for (int32 Idx = 0; Idx < Helper.Num(); ++Idx)
        {
            if (UPoseSearchFeatureChannel* Channel = Cast<UPoseSearchFeatureChannel>(InnerObjProp->GetObjectPropertyValue(Helper.GetRawPtr(Idx))))
            {
                Out.Add(Channel);
            }
        }
        return Out;
    }

    // UPoseSearchSchema::FindFirstChannelOfType<T>() is templated, so we
    // can't call it dynamically. Instead we look for a cast match on ChannelClass among the SOURCE channels,
    // so a schema that did not finalize still finds the channel it has instead of getting a duplicate.
    UPoseSearchFeatureChannel* FindChannelOfClass(
        UPoseSearchSchema* Schema, const UClass* ChannelClass)
    {
        if (!Schema || !ChannelClass)
        {
            return nullptr;
        }
        for (UPoseSearchFeatureChannel* Channel : PoseSearch_SourceChannels(Schema))
        {
            if (Channel->IsA(ChannelClass))
            {
                return Channel;
            }
        }
        return nullptr;
    }

    // Whether the schema finalized, and the source channel count next to the finalized one: a schema whose
    // channels do not finalize has SchemaCardinality 0, cannot be built, and says so here instead of in silence.
    void PoseSearch_AddFinalizeState(const TSharedPtr<FJsonObject>& Obj, UPoseSearchSchema* Schema)
    {
        const bool bFinalized = Schema->SchemaCardinality > 0;
        Obj->SetNumberField(TEXT("source_channel_count"), PoseSearch_SourceChannels(Schema).Num());
        Obj->SetBoolField(TEXT("finalized"), bFinalized);
        if (!bFinalized)
        {
            Obj->SetStringField(TEXT("finalize_warning"),
                TEXT("The schema did not finalize (schema_cardinality 0), so build_pose_search_database_index refuses it: ")
                TEXT("usually a channel names a bone its skeleton lacks (the default Pose channel uses the UE mannequin's ")
                TEXT("foot and hand bones), and LogPoseSearch names the channel. Remove that channel with ")
                TEXT("remove_pose_search_channel_from_schema, or give the schema a skeleton that has those bones."));
        }
    }

    // The Weight UPROPERTY of a channel class: a float on each concrete channel class (Pose, Trajectory...), not on
    // the base UPoseSearchFeatureChannel. Null when the class has none.
    FFloatProperty* PoseSearch_WeightProperty(const UClass* ChannelClass)
    {
        return ChannelClass ? FindFProperty<FFloatProperty>(ChannelClass, TEXT("Weight")) : nullptr;
    }

    // The error of an edit whose verdict needs BOTH its effect, measured into AppliedField, and the save of its asset
    // (empty when both hold): an effect that re-read false is named as the cause even when the save went through.
    FString PoseSearch_EditError(bool bApplied, const TCHAR* AppliedField, bool bSaved, const TCHAR* Command)
    {
        if (!bApplied)
        {
            return mcp_common::MeasuredOutcomeError(Command, AppliedField);
        }
        return bSaved ? FString() : mcp_common::SavedOutcomeError(Command);
    }

    // The schema's finalized channels as [{ class, channel_name, weight }] (weight 1 without a Weight property).
    TArray<TSharedPtr<FJsonValue>> PoseSearch_ChannelsJson(const UPoseSearchSchema* Schema)
    {
        TArray<TSharedPtr<FJsonValue>> ChannelsJson;
        for (const TObjectPtr<UPoseSearchFeatureChannel>& ChannelPtr : Schema->GetChannels())
        {
            if (!ChannelPtr)
            {
                continue;
            }
            TSharedPtr<FJsonObject> ChanObj = MakeShared<FJsonObject>();
            ChanObj->SetStringField(TEXT("class"), ChannelPtr->GetClass()->GetName());
            ChanObj->SetStringField(TEXT("channel_name"),
                ChannelPtr->GetClass()->GetName().Replace(TEXT("PoseSearchFeatureChannel_"), TEXT("")));
            const FFloatProperty* WeightProp = PoseSearch_WeightProperty(ChannelPtr->GetClass());
            ChanObj->SetNumberField(TEXT("weight"),
                WeightProp ? WeightProp->GetPropertyValue_InContainer(ChannelPtr) : 1.0f);
            ChannelsJson.Add(MakeShared<FJsonValueObject>(ChanObj));
        }
        return ChannelsJson;
    }
}

// ---------------------------------------------------------------------------
// create_pose_search_schema
// ---------------------------------------------------------------------------
// MCP:create_pose_search_schema - Create a UPoseSearchSchema data asset at package_path/name (package_path defaults to /Game/MCP) bound to the USkeleton at skeleton_path, with sample_rate clamped to 1..240 and the default Trajectory and Pose channels, then save it. The default Pose channel uses the UE mannequin's foot and hand bones, so on a skeleton without them (the default SkeletalCube one included) the schema does not finalize: finalized false, schema_cardinality 0 and a finalize_warning, and build_pose_search_database_index refuses it until that channel goes (remove_pose_search_channel_from_schema) or the skeleton changes. Idempotent: a schema already at that path is returned unchanged with already_existed true and saved false, nothing saved, its skeleton_path and skeleton_paths read from it; the requested skeleton and sample_rate are not applied, and that skeleton is not even loaded. An invalid path, an asset of another class there, or for a new schema a skeleton that does not load, is an error; a failed save of a new schema makes success false. Next create a database with create_pose_search_database; add channels with add_pose_search_channel_to_schema, change settings with set_properties, and inspect it with get_pose_search_schema_info.
//   @param name - Asset name (e.g. 'PoseSearchSchema_Example').
//   @param package_path - Target content package path (default /Game/MCP); trailing slashes are stripped.
//   @param skeleton_path - Asset path of the USkeleton (default /Engine/EngineMeshes/SkeletalCube_Skeleton); loaded only for a schema this call creates.
//   @param sample_rate - Schema SampleRate (int, ClampMin=1, ClampMax=240; default 30); out-of-range values are clamped, and it is applied only to a schema this call creates.
//   @returns { name, package_path, asset_path, schema_path, skeleton_path, skeleton_paths, sample_rate, schema_cardinality, channel_count (finalized), source_channel_count, finalized, finalize_warning?, created, already_existed, saved, save_error, message }
TSharedPtr<FJsonObject> HandleCreatePoseSearchSchema(const TSharedPtr<FJsonObject>& Params)
{
    FString Name;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("name"), Name)) { return Missing; }

    FString PackagePath;
    if (!Params->TryGetStringField(TEXT("package_path"), PackagePath) || PackagePath.IsEmpty())
    {
        PackagePath = kDefaultPackagePath;
    }
    PackagePath = AnimAssetUtils::StripTrailingSlashes(PackagePath);

    FString SkeletonPath = kDefaultSkeletonPath;
    Params->TryGetStringField(TEXT("skeleton_path"), SkeletonPath);
    if (SkeletonPath.IsEmpty())
    {
        SkeletonPath = kDefaultSkeletonPath;
    }

    int32 SampleRate = 30;
    Params->TryGetNumberField(TEXT("sample_rate"), SampleRate);
    // Mirror the UPROPERTY meta (ClampMin=1, ClampMax=240) so we never write
    // out-of-range values that PostEditChange would log and clamp anyway.
    SampleRate = FMath::Clamp(SampleRate, 1, 240);

    const FString FullPath = FString::Printf(TEXT("%s/%s"), *PackagePath, *Name);
    if (TSharedPtr<FJsonObject> Error = mcp_common::InvalidPackageNameReply(FullPath)) { return Error; }

    auto BuildPayload = [&](UPoseSearchSchema* Schema, bool bCreated) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
        Payload->SetStringField(TEXT("name"), Name);
        Payload->SetStringField(TEXT("package_path"), PackagePath);
        Payload->SetStringField(TEXT("asset_path"), Schema->GetPathName());
        Payload->SetStringField(TEXT("schema_path"), FullPath);
        // The schema's own skeletons, read back from it rather than echoed from the request: skeleton_path is
        // the first one, skeleton_paths all of them.
        TArray<FString> SkeletonPaths;
        for (const FPoseSearchRoledSkeleton& RoledSkeleton : Schema->GetRoledSkeletons())
        {
            if (RoledSkeleton.Skeleton)
            {
                SkeletonPaths.Add(RoledSkeleton.Skeleton->GetPathName());
            }
        }
        Payload->SetStringField(TEXT("skeleton_path"), SkeletonPaths.IsEmpty() ? FString() : SkeletonPaths[0]);
        TArray<TSharedPtr<FJsonValue>> SkeletonPathsJson;
        for (const FString& Path : SkeletonPaths)
        {
            SkeletonPathsJson.Add(MakeShared<FJsonValueString>(Path));
        }
        Payload->SetArrayField(TEXT("skeleton_paths"), SkeletonPathsJson);
        Payload->SetNumberField(TEXT("sample_rate"), Schema->SampleRate);
        Payload->SetNumberField(TEXT("schema_cardinality"), Schema->SchemaCardinality);
        Payload->SetNumberField(TEXT("channel_count"), Schema->GetChannels().Num());
        PoseSearch_AddFinalizeState(Payload, Schema);
        Payload->SetBoolField(TEXT("created"), bCreated);
        return Payload;
    };

    // Idempotent: an existing schema is returned as it is. Nothing is applied to it, so nothing is saved, and
    // the requested skeleton is not needed.
    if (UPoseSearchSchema* Existing = AnimAssetUtils::FindExisting<UPoseSearchSchema>(FullPath))
    {
        TSharedPtr<FJsonObject> Obj = BuildPayload(Existing, /*bCreated=*/false);
        Obj->SetBoolField(TEXT("already_existed"), true);
        Obj->SetBoolField(TEXT("saved"), false);
        Obj->SetStringField(TEXT("message"),
            TEXT("UPoseSearchSchema already exists; loaded the existing asset unchanged, nothing saved"));
        return mcp_common::MakeNoChangeReply(Obj, TEXT("AnimAssetUtils::FindExisting loaded a UPoseSearchSchema at that path"));
    }
    // An asset of another class at that path is refused before the skeleton is loaded.
    if (const FString Conflict = mcp_common::AssetNameConflict(FullPath, Name, UPoseSearchSchema::StaticClass()); !Conflict.IsEmpty())
    {
        return mcp_common::MakeErrorReply(Conflict);
    }

    // Loading a path with "//" would create its package, and CreatePackage aborts the editor on such a name.
    if (TSharedPtr<FJsonObject> Error = mcp_common::InvalidPackageNameReply(SkeletonPath)) { return Error; }
    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SkeletonPath, TEXT("Skeleton"), Skeleton)) { return Error; }

    // NewObject direct — UPoseSearchSchemaFactory opens a modal skeleton picker
    // via ConfigureProperties() which is not headless-safe. AddDefaultChannels()
    // internally AddChannel(UPoseSearchFeatureChannel_Trajectory) +
    // AddChannel(UPoseSearchFeatureChannel_Pose) + Finalize(), so the resulting
    // schema is FinalizedChannels-ready by the time we save.
    FString CreateError;
    UPoseSearchSchema* Schema = mcp_common::NewAssetInPackage<UPoseSearchSchema>(FullPath, Name,
        TEXT("Failed to create UPoseSearchSchema"), CreateError);
    if (!Schema)
    {
        return mcp_common::MakeErrorReply(CreateError);
    }

    Schema->SampleRate = SampleRate;
    Schema->AddSkeleton(Skeleton);

    // AddDefaultChannels appends Trajectory + Pose and calls Finalize()
    // (PoseSearchSchema.cpp) — SchemaCardinality lands > 0 with no extra
    // PostEditChange hop.
    Schema->AddDefaultChannels();

    FAssetRegistryModule::AssetCreated(Schema);

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    TSharedPtr<FJsonObject> Obj = BuildPayload(Schema, /*bCreated=*/true);
    Obj->SetBoolField(TEXT("already_existed"), false);
    Obj->SetStringField(TEXT("message"), bSaved
        ? TEXT("UPoseSearchSchema created and saved to disk")
        : FString::Printf(TEXT("UPoseSearchSchema created but save failed: %s"), *SaveError));
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("create_pose_search_schema"), SaveError);
}

// ---------------------------------------------------------------------------
// create_pose_search_database
// ---------------------------------------------------------------------------
// MCP:create_pose_search_database - Create a UPoseSearchDatabase data asset at package_path/name (package_path defaults to /Game/MCP) whose Schema is the UPoseSearchSchema at schema_path, with no animation assets yet, then save it. Idempotent: a database already at that path is returned unchanged with already_existed true and saved false, nothing saved, its schema_path read from it; the requested schema is not applied, and not even loaded. An invalid path, an asset of another class there, or for a new database a schema that does not load, is an error; a failed save of a new database makes success false. Create the schema with create_pose_search_schema; change the schema of an existing database with set_pose_search_database_schema; add animations with add_animation_asset_to_pose_search_database, then run build_pose_search_database_index.
//   @param name - Asset name (e.g. 'PoseSearchDatabase_Example').
//   @param package_path - Target content package path (default /Game/MCP).
//   @param schema_path - Asset path of an existing UPoseSearchSchema (required); loaded only for a database this call creates.
//   @returns { name, package_path, asset_path, database_path, schema_path, schema_cardinality, animation_asset_count, created, already_existed, saved, save_error, message }
TSharedPtr<FJsonObject> HandleCreatePoseSearchDatabase(const TSharedPtr<FJsonObject>& Params)
{
    FString Name;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("name"), Name)) { return Missing; }

    FString PackagePath;
    if (!Params->TryGetStringField(TEXT("package_path"), PackagePath) || PackagePath.IsEmpty())
    {
        PackagePath = kDefaultPackagePath;
    }
    PackagePath = AnimAssetUtils::StripTrailingSlashes(PackagePath);

    FString SchemaPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("schema_path"), SchemaPath)) { return Missing; }

    const FString FullPath = FString::Printf(TEXT("%s/%s"), *PackagePath, *Name);
    if (TSharedPtr<FJsonObject> Error = mcp_common::InvalidPackageNameReply(FullPath)) { return Error; }

    auto BuildPayload = [&](UPoseSearchDatabase* Database, bool bCreated) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
        Payload->SetStringField(TEXT("name"), Name);
        Payload->SetStringField(TEXT("package_path"), PackagePath);
        Payload->SetStringField(TEXT("asset_path"), Database->GetPathName());
        Payload->SetStringField(TEXT("database_path"), FullPath);
        // The database's own schema, read back from it rather than echoed from the request.
        Payload->SetStringField(TEXT("schema_path"), Database->Schema ? Database->Schema->GetPathName() : FString());
        Payload->SetNumberField(TEXT("schema_cardinality"),
            Database->Schema ? Database->Schema->SchemaCardinality : 0);
        Payload->SetNumberField(TEXT("animation_asset_count"), Database->GetNumAnimationAssets());
        Payload->SetBoolField(TEXT("created"), bCreated);
        return Payload;
    };

    // Idempotent: an existing database is returned as it is. Nothing is applied to it, so nothing is saved, and
    // the requested schema is not needed.
    if (UPoseSearchDatabase* Existing = AnimAssetUtils::FindExisting<UPoseSearchDatabase>(FullPath))
    {
        TSharedPtr<FJsonObject> Obj = BuildPayload(Existing, /*bCreated=*/false);
        Obj->SetBoolField(TEXT("already_existed"), true);
        Obj->SetBoolField(TEXT("saved"), false);
        Obj->SetStringField(TEXT("message"),
            TEXT("UPoseSearchDatabase already exists; loaded the existing asset unchanged, nothing saved"));
        return mcp_common::MakeNoChangeReply(Obj, TEXT("AnimAssetUtils::FindExisting loaded a UPoseSearchDatabase at that path"));
    }
    // An asset of another class at that path is refused before the schema is loaded.
    if (const FString Conflict = mcp_common::AssetNameConflict(FullPath, Name, UPoseSearchDatabase::StaticClass()); !Conflict.IsEmpty())
    {
        return mcp_common::MakeErrorReply(Conflict);
    }

    // Loading a path with "//" would create its package, and CreatePackage aborts the editor on such a name.
    if (TSharedPtr<FJsonObject> Error = mcp_common::InvalidPackageNameReply(SchemaPath)) { return Error; }
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SchemaPath, TEXT("UPoseSearchSchema"), Schema)) { return Error; }

    FString CreateError;
    UPoseSearchDatabase* Database = mcp_common::NewAssetInPackage<UPoseSearchDatabase>(FullPath, Name,
        TEXT("Failed to create UPoseSearchDatabase"), CreateError);
    if (!Database)
    {
        return mcp_common::MakeErrorReply(CreateError);
    }

    // TObjectPtr<const UPoseSearchSchema> — assigning a non-const UPoseSearchSchema*
    // implicitly converts to const UPoseSearchSchema* via the TObjectPtr ctor.
    Database->Schema = Schema;

    FAssetRegistryModule::AssetCreated(Database);

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Database->GetPackage(), Database, SaveError);

    TSharedPtr<FJsonObject> Obj = BuildPayload(Database, /*bCreated=*/true);
    Obj->SetBoolField(TEXT("already_existed"), false);
    Obj->SetStringField(TEXT("message"), bSaved
        ? TEXT("UPoseSearchDatabase created and saved to disk")
        : FString::Printf(TEXT("UPoseSearchDatabase created but save failed: %s"), *SaveError));
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("create_pose_search_database"), SaveError);
}

// ---------------------------------------------------------------------------
// add_pose_search_channel_to_schema
// ---------------------------------------------------------------------------
// MCP:add_pose_search_channel_to_schema - Add a feature channel (what motion matching compares: Pose, Trajectory, Position, Velocity or Heading) to a Pose Search schema, or, when the schema already has a channel of that class, set that channel's weight instead (already_existed true), then re-finalize the schema and save it. Use it to shape what a database built on the schema matches on; remove one with remove_pose_search_channel_from_schema, read the result with get_pose_search_schema_info, and rebuild the index afterwards with build_pose_search_database_index, which this does not do. Idempotent per channel class: the check looks at every channel the schema has, finalized or not, so a repeat call never adds a duplicate. finalized says whether the schema finalized with the change: when false (schema_cardinality 0, a finalize_warning, usually a channel naming a bone the skeleton lacks) the channel is still added and saved, but the schema cannot be built until that is fixed. An unknown channel_type or a schema that does not load is an error and nothing changes; a new channel missing from the schema afterwards, a weight that re-reads different from the request, or a failed save answers success false with the change kept in memory.
//   @param schema_path - Asset path of the UPoseSearchSchema (required).
//   @param channel_type - One of 'Pose', 'Trajectory', 'Position', 'Velocity', 'Heading' (required).
//   @param weight - How much this channel counts against the others when matching, a float >= 0 (default 1.0); omitting it on an existing channel resets that channel's weight to 1.0.
//   @returns { schema_path, channel_type, channel_class, weight (re-read), requested_weight, weight_applied, schema_cardinality, channel_count (finalized), source_channel_count, finalized, finalize_warning?, added, already_existed, weight_updated, saved, save_error?, message }
TSharedPtr<FJsonObject> HandleAddPoseSearchChannelToSchema(const TSharedPtr<FJsonObject>& Params)
{
    FString SchemaPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("schema_path"), SchemaPath)) { return Missing; }

    FString ChannelType;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("channel_type"), ChannelType)) { return Missing; }

    double WeightD = 1.0;
    Params->TryGetNumberField(TEXT("weight"), WeightD);
    const float Weight = static_cast<float>(WeightD);

    UClass* ChannelClass = ResolveChannelClass(ChannelType);
    if (!ChannelClass)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Unknown channel_type '%s' (expected Pose|Trajectory|Position|Velocity|Heading)"),
                *ChannelType));
    }

    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SchemaPath, TEXT("UPoseSearchSchema"), Schema)) { return Error; }

    Schema->Modify();

    // Weight is a public float UPROPERTY of the concrete channel classes (Pose/Trajectory/Position/etc.), not of the
    // base UPoseSearchFeatureChannel, so it is written and read back by reflection for any channel subclass.
    FFloatProperty* WeightProp = PoseSearch_WeightProperty(ChannelClass);

    // Channel is the channel the call wrote, read after the finalize: weight is what it stores, weight_applied
    // whether that is the requested weight (also returned in bOutWeightApplied), added whether a new channel is
    // among the schema's source channels.
    auto BuildPayload = [&](const UPoseSearchFeatureChannel* Channel, bool bAlreadyExisted, bool bAdded,
        bool& bOutWeightApplied) -> TSharedPtr<FJsonObject>
    {
        const float StoredWeight = WeightProp ? WeightProp->GetPropertyValue_InContainer(Channel) : 1.0f;
        bOutWeightApplied = WeightProp != nullptr && FMath::IsNearlyEqual(StoredWeight, Weight);
        TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
        Payload->SetStringField(TEXT("schema_path"), SchemaPath);
        Payload->SetStringField(TEXT("channel_type"), ChannelType);
        Payload->SetStringField(TEXT("channel_class"), ChannelClass->GetName());
        Payload->SetNumberField(TEXT("weight"), StoredWeight);
        Payload->SetNumberField(TEXT("requested_weight"), Weight);
        Payload->SetBoolField(TEXT("weight_applied"), bOutWeightApplied);
        Payload->SetNumberField(TEXT("schema_cardinality"), Schema->SchemaCardinality);
        Payload->SetNumberField(TEXT("channel_count"), Schema->GetChannels().Num());
        PoseSearch_AddFinalizeState(Payload, Schema);
        Payload->SetBoolField(TEXT("added"), bAdded);
        Payload->SetBoolField(TEXT("already_existed"), bAlreadyExisted);
        Payload->SetBoolField(TEXT("weight_updated"), bAlreadyExisted && bOutWeightApplied);
        return Payload;
    };

    // Idempotent: if a channel of this exact class is already on the schema,
    // update its Weight and return already_existed=true (no append).
    if (UPoseSearchFeatureChannel* Existing = FindChannelOfClass(Schema, ChannelClass))
    {
        if (WeightProp)
        {
            WeightProp->SetPropertyValue_InContainer(Existing, Weight);
        }

        // PostEditChange triggers Schema's WITH_EDITOR PostEditChangeProperty
        // override, which calls Finalize() (PoseSearchSchema.cpp). This is
        // the canonical external-Finalize path — Schema::Finalize() is private.
        Schema->PostEditChange();

        FString SaveError;
        const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

        bool bWeightApplied = false;
        TSharedPtr<FJsonObject> Obj = BuildPayload(Existing, /*bAlreadyExisted=*/true, /*bAdded=*/false, bWeightApplied);
        Obj->SetStringField(TEXT("message"), !bWeightApplied
            ? FString(TEXT("Channel of requested type already existed, but its weight re-reads different from the request"))
            : bSaved
            ? FString(TEXT("Channel of requested type already existed; weight updated and saved"))
            : FString::Printf(TEXT("Channel exists, weight updated, save failed: %s"), *SaveError));
        mcp_common::AddSaveOutcome(Obj, bSaved, SaveError);
        return mcp_common::MakeOutcomeReply(Obj, bWeightApplied && bSaved,
            PoseSearch_EditError(bWeightApplied, TEXT("weight_applied"), bSaved, TEXT("add_pose_search_channel_to_schema")));
    }

    // Append a fresh channel instance and let the post-edit finalize it.
    UPoseSearchFeatureChannel* NewChannel = NewObject<UPoseSearchFeatureChannel>(Schema, ChannelClass,
        NAME_None, RF_Transactional);
    if (!NewChannel)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Failed to NewObject channel of class %s"), *ChannelClass->GetName()));
    }
    if (WeightProp)
    {
        WeightProp->SetPropertyValue_InContainer(NewChannel, Weight);
    }
    Schema->AddChannel(NewChannel);

    // PostEditChange -> Schema's override -> Finalize() (private but reached via
    // the editor override). After this, SchemaCardinality reflects the new
    // channel and GetChannels() includes it.
    Schema->PostEditChange();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    // Read back: the new channel is one of the schema's source channels, finalized or not.
    const bool bAdded = PoseSearch_SourceChannels(Schema).Contains(NewChannel);
    bool bWeightApplied = false;
    TSharedPtr<FJsonObject> Obj = BuildPayload(NewChannel, /*bAlreadyExisted=*/false, bAdded, bWeightApplied);
    Obj->SetStringField(TEXT("message"), !bAdded
        ? FString(TEXT("The new channel is not among the schema's channels after AddChannel; nothing was added"))
        : !bWeightApplied
        ? FString(TEXT("Channel added, but its weight re-reads different from the request"))
        : bSaved
        ? FString(TEXT("Channel added and saved"))
        : FString::Printf(TEXT("Channel added but save failed: %s"), *SaveError));
    mcp_common::AddSaveOutcome(Obj, bSaved, SaveError);
    return mcp_common::MakeOutcomeReply(Obj, bAdded && bWeightApplied && bSaved,
        PoseSearch_EditError(bAdded && bWeightApplied, bAdded ? TEXT("weight_applied") : TEXT("added"), bSaved,
            TEXT("add_pose_search_channel_to_schema")));
}

// ---------------------------------------------------------------------------
// remove_pose_search_channel_from_schema  (inverse of add_pose_search_channel_to_schema)
// ---------------------------------------------------------------------------
// MCP:remove_pose_search_channel_from_schema - Remove one feature channel (a UPoseSearchFeatureChannel_* such as Pose or Trajectory) from a motion-matching UPoseSearchSchema, chosen by index or by type, in one undo step; the schema is then re-finalized (PostEditChange) and saved. The inverse of add_pose_search_channel_to_schema; to only lower a channel's influence, set its weight with that tool instead. List the channels first with get_pose_search_schema_info, and rebuild every database that uses the schema with build_pose_search_database_index afterwards, since the old index no longer matches. An index out of range or no channel of that type is a success with removed=false, already_absent=true and nothing saved. Not idempotent: indices shift after a removal, and by type each call takes the next channel of that class. Passing neither selector, an unknown channel_type, or a schema that does not load is an error. previous_count and channel_count count the schema's source channels (the list channel_index indexes) before and after the call, so a removal shows as one less; finalized_channel_count is the finalized view, 0 when finalizing fails, and finalized and finalize_warning say whether the schema finalized. removed is read back (the source list is one shorter without that channel); a channel still there, or a failed save (always while PIE runs, saved=false and save_error), makes success false.
//   @param schema_path - UPoseSearchSchema asset as a package or object path, e.g. "/Game/MotionMatching/PSS_Locomotion" (required).
//   @param channel_index - 0-based index into the schema's source channel list (the order of get_pose_search_schema_info's finalized_channels once the schema is finalized; that tool lists none before); takes precedence over channel_type when both are given.
//   @param channel_type - "Pose", "Trajectory", "Position", "Velocity" or "Heading", case ignored; removes the first channel of that class, subclasses included. Used only when channel_index is absent.
//   @returns { schema_path, channel_index, channel_type, channel_class, schema_cardinality, channel_count (source, after), previous_count (source, before), finalized_channel_count, source_channel_count, finalized, finalize_warning?, removed, already_absent, saved, save_error?, message }
TSharedPtr<FJsonObject> HandleRemovePoseSearchChannelFromSchema(const TSharedPtr<FJsonObject>& Params)
{
    FString SchemaPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("schema_path"), SchemaPath)) { return Missing; }

    // Two addressing modes, mirroring the twin's channel_type + the by-index
    // idiom of remove_animation_asset_from_pose_search_database. channel_index
    // is unambiguous and takes precedence; channel_type resolves the first
    // channel of that UClass (same ResolveChannelClass the add path uses).
    int32 ChannelIndex = INDEX_NONE;
    const bool bHasIndex = Params->TryGetNumberField(TEXT("channel_index"), ChannelIndex);

    FString ChannelType;
    const bool bHasType = Params->TryGetStringField(TEXT("channel_type"), ChannelType) && !ChannelType.IsEmpty();

    if (!bHasIndex && !bHasType)
    {
        return mcp_common::MakeErrorReply(
            TEXT("Provide channel_index (0-based) or channel_type (Pose|Trajectory|Position|Velocity|Heading)"));
    }

    UClass* ChannelClass = nullptr;
    if (!bHasIndex)
    {
        ChannelClass = ResolveChannelClass(ChannelType);
        if (!ChannelClass)
        {
            return mcp_common::MakeErrorReply(
                FString::Printf(TEXT("Unknown channel_type '%s' (expected Pose|Trajectory|Position|Velocity|Heading)"),
                    *ChannelType));
        }
    }

    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SchemaPath, TEXT("UPoseSearchSchema"), Schema)) { return Error; }

    // The source-of-truth Channels array (TArray<TObjectPtr<UPoseSearchFeatureChannel>>)
    // is a PRIVATE UPROPERTY (PoseSearchSchema.h) fed by AddChannel — GetChannels()
    // returns the DERIVED FinalizedChannels view, not this backing store. AddChannel
    // does Channels.Add (PoseSearchSchema.cpp) and Finalize() rebuilds
    // FinalizedChannels from Channels (PoseSearchSchema.cpp). There is no
    // public RemoveChannel, so we resize Channels by reflection via FScriptArrayHelper
    // (same private-array-resize idiom as remove_smart_object_slot) — this destructs
    // the removed TObjectPtr element through the property's reflection.
    FArrayProperty* ChannelsProp = FindFProperty<FArrayProperty>(
        UPoseSearchSchema::StaticClass(), TEXT("Channels"));
    if (!ChannelsProp)
    {
        return mcp_common::MakeErrorReply(
            TEXT("UPoseSearchSchema::Channels property not found (engine layout changed)"));
    }
    FScriptArrayHelper Helper(ChannelsProp, ChannelsProp->ContainerPtrToValuePtr<void>(Schema));
    const int32 PreviousCount = Helper.Num();

    // Resolve the concrete index to remove from the backing Channels array.
    // Index mode: use it directly. Type mode: find the first element whose
    // TObjectPtr resolves to an instance of ChannelClass. The element type is
    // FObjectPropertyBase (TObjectPtr), so we read the pointer via the inner
    // property to identify the class without instantiating anything.
    int32 RemoveIndex = INDEX_NONE;
    UClass* ResolvedClass = nullptr;
    if (bHasIndex)
    {
        if (ChannelIndex >= 0 && ChannelIndex < PreviousCount)
        {
            RemoveIndex = ChannelIndex;
            if (const FObjectPropertyBase* InnerObjProp = CastField<FObjectPropertyBase>(ChannelsProp->Inner))
            {
                if (const UObject* Elem = InnerObjProp->GetObjectPropertyValue(Helper.GetRawPtr(RemoveIndex)))
                {
                    ResolvedClass = Elem->GetClass();
                }
            }
        }
    }
    else if (const FObjectPropertyBase* InnerObjProp = CastField<FObjectPropertyBase>(ChannelsProp->Inner))
    {
        for (int32 Idx = 0; Idx < PreviousCount; ++Idx)
        {
            const UObject* Elem = InnerObjProp->GetObjectPropertyValue(Helper.GetRawPtr(Idx));
            if (Elem && Elem->IsA(ChannelClass))
            {
                RemoveIndex = Idx;
                ResolvedClass = Elem->GetClass();
                break;
            }
        }
    }

    auto BuildPayload = [&](bool bRemoved) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
        Payload->SetStringField(TEXT("schema_path"), SchemaPath);
        Payload->SetNumberField(TEXT("channel_index"), bHasIndex ? ChannelIndex : RemoveIndex);
        Payload->SetStringField(TEXT("channel_type"), bHasType ? ChannelType : FString());
        Payload->SetStringField(TEXT("channel_class"),
            ResolvedClass ? ResolvedClass->GetName()
                          : (ChannelClass ? ChannelClass->GetName() : FString()));
        Payload->SetNumberField(TEXT("schema_cardinality"), Schema->SchemaCardinality);
        // channel_count and previous_count count the same list, the schema's source channels (the one channel_index
        // indexes), after and before; the finalized view, empty when finalizing fails, is finalized_channel_count.
        Payload->SetNumberField(TEXT("channel_count"), Helper.Num());
        Payload->SetNumberField(TEXT("previous_count"), PreviousCount);
        Payload->SetNumberField(TEXT("finalized_channel_count"), Schema->GetChannels().Num());
        PoseSearch_AddFinalizeState(Payload, Schema);
        Payload->SetBoolField(TEXT("removed"), bRemoved);
        Payload->SetBoolField(TEXT("already_absent"), !bRemoved);
        return Payload;
    };

    // Idempotent: no matching channel (out-of-range index, or no channel of the
    // requested type) -> removed=false + already_absent=true, no write/save. This
    // mirrors the out-of-range note idiom of remove_animation_asset_from_pose_search_database.
    if (RemoveIndex == INDEX_NONE)
    {
        TSharedPtr<FJsonObject> Obj = BuildPayload(/*bRemoved=*/false);
        Obj->SetBoolField(TEXT("saved"), false);
        Obj->SetStringField(TEXT("message"), bHasIndex
            ? FString::Printf(TEXT("channel_index %d out of range [0, %d); nothing removed, nothing saved"), ChannelIndex, PreviousCount)
            : FString::Printf(TEXT("No channel of type '%s' on schema; nothing removed, nothing saved"), *ChannelType));
        return mcp_common::MakeNoChangeReply(Obj, bHasIndex
            ? TEXT("FScriptArrayHelper::Num of UPoseSearchSchema::Channels is at most channel_index")
            : TEXT("UPoseSearchSchema::Channels holds no channel of that class"));
    }

    const FObjectPropertyBase* ChannelPtrProp = CastField<FObjectPropertyBase>(ChannelsProp->Inner);
    const UObject* RemovedChannel = ChannelPtrProp ? ChannelPtrProp->GetObjectPropertyValue(Helper.GetRawPtr(RemoveIndex)) : nullptr;

    Schema->Modify();

    // Resize Channels via reflection (destructs the removed TObjectPtr element).
    Helper.RemoveValues(RemoveIndex, 1);

    // PostEditChange triggers the schema's WITH_EDITOR PostEditChangeProperty
    // override (PoseSearchSchema.cpp), which calls the private Finalize() — this
    // rebuilds FinalizedChannels from the now-shorter Channels and recomputes
    // SchemaCardinality. Same canonical external-Finalize path the add-twin uses.
    Schema->PostEditChange();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    // Read back: the source list is one shorter and no longer holds the removed channel.
    const bool bRemoved = Helper.Num() == PreviousCount - 1
        && !PoseSearch_SourceChannels(Schema).Contains(RemovedChannel);
    TSharedPtr<FJsonObject> Obj = BuildPayload(bRemoved);
    Obj->SetStringField(TEXT("message"), !bRemoved
        ? FString(TEXT("The channel is still in the schema's source channels after the removal"))
        : bSaved
        ? FString(TEXT("Channel removed and saved"))
        : FString::Printf(TEXT("Channel removed but save failed: %s"), *SaveError));
    mcp_common::AddSaveOutcome(Obj, bSaved, SaveError);
    return mcp_common::MakeOutcomeReply(Obj, bRemoved && bSaved,
        PoseSearch_EditError(bRemoved, TEXT("removed"), bSaved, TEXT("remove_pose_search_channel_from_schema")));
}

// ---------------------------------------------------------------------------
// add_animation_asset_to_pose_search_database
// ---------------------------------------------------------------------------
// MCP:add_animation_asset_to_pose_search_database - Append an animation asset to a UPoseSearchDatabase as an enabled entry over its full range, then save the database; an asset already in it is left alone (already_existed=true, saved=false, nothing saved). The asset type is not checked, and the search index is not rebuilt: run build_pose_search_database_index afterwards. added is read back (one more entry, holding the asset); false, or a failed save, makes success false.
//   @param database_path - Asset path of the UPoseSearchDatabase (required).
//   @param animation_asset_path - Asset path of a UAnimSequenceBase / UAnimComposite / UAnimMontage / UBlendSpace (required).
//   @returns { database_path, animation_asset_path, animation_asset_count, added, already_existed, saved, message }
TSharedPtr<FJsonObject> HandleAddAnimationAssetToPoseSearchDatabase(const TSharedPtr<FJsonObject>& Params)
{
    FString DatabasePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("database_path"), DatabasePath)) { return Missing; }

    FString AnimationAssetPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("animation_asset_path"), AnimationAssetPath)) { return Missing; }

    UPoseSearchDatabase* Database = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(DatabasePath, TEXT("UPoseSearchDatabase"), Database)) { return Error; }

    // Loaded as a UObject: the engine's FPoseSearchDatabaseAnimationAsset
    // holds a UObject* (UPROPERTY TObjectPtr<UObject> AnimAsset). The static
    // type-erasure lets the database accept any animatable asset kind.
    UObject* AnimAsset = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(AnimationAssetPath, TEXT("Animation asset"), AnimAsset)) { return Error; }

    // Idempotent: UPoseSearchDatabase::Contains(const UObject*) const is the
    // canonical dedup check (PoseSearchDatabase.h) — checks CachedAssetMap.
    if (Database->Contains(AnimAsset))
    {
        TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
        Obj->SetStringField(TEXT("database_path"), DatabasePath);
        Obj->SetStringField(TEXT("animation_asset_path"), AnimationAssetPath);
        Obj->SetNumberField(TEXT("animation_asset_count"), Database->GetNumAnimationAssets());
        Obj->SetBoolField(TEXT("added"), false);
        Obj->SetBoolField(TEXT("already_existed"), true);
        Obj->SetBoolField(TEXT("saved"), false);
        Obj->SetStringField(TEXT("message"), TEXT("Animation asset already in database; nothing added, nothing saved"));
        return mcp_common::MakeNoChangeReply(Obj, TEXT("UPoseSearchDatabase::Contains found the animation asset"));
    }

    Database->Modify();
    const int32 PreviousCount = Database->GetNumAnimationAssets();

    // Defaults match a freshly-authored asset entry: bEnabled=true,
    // SamplingRange={0,0} (entire frame range), MirrorOption=UnmirroredOnly.
    FPoseSearchDatabaseAnimationAsset NewAsset;
    NewAsset.AnimAsset = AnimAsset;
    NewAsset.bEnabled = true;
    NewAsset.SamplingRange = FFloatInterval(0.f, 0.f);
    Database->AddAnimationAsset(NewAsset);

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Database->GetPackage(), Database, SaveError);

    // Read back: one more entry, and the appended one holds the asset.
    const int32 NewCount = Database->GetNumAnimationAssets();
    const FPoseSearchDatabaseAnimationAsset* AddedEntry =
        NewCount == PreviousCount + 1 ? Database->GetDatabaseAnimationAsset(PreviousCount) : nullptr;
    const bool bAdded = AddedEntry && AddedEntry->GetAnimationAsset() == AnimAsset;

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("database_path"), DatabasePath);
    Obj->SetStringField(TEXT("animation_asset_path"), AnimationAssetPath);
    Obj->SetNumberField(TEXT("animation_asset_count"), NewCount);
    Obj->SetBoolField(TEXT("added"), bAdded);
    Obj->SetBoolField(TEXT("already_existed"), false);
    Obj->SetStringField(TEXT("message"), !bAdded
        ? FString(TEXT("The database holds no new entry for the animation asset after AddAnimationAsset"))
        : bSaved
        ? FString(TEXT("Animation asset added and saved"))
        : FString::Printf(TEXT("Animation asset added but save failed: %s"), *SaveError));
    mcp_common::AddSaveOutcome(Obj, bSaved, SaveError);
    return mcp_common::MakeOutcomeReply(Obj, bAdded && bSaved,
        PoseSearch_EditError(bAdded, TEXT("added"), bSaved, TEXT("add_animation_asset_to_pose_search_database")));
}

// ---------------------------------------------------------------------------
// build_pose_search_database_index
// ---------------------------------------------------------------------------
// MCP:build_pose_search_database_index - Start a fresh build of the motion-matching search index of a UPoseSearchDatabase (FAsyncPoseSearchDatabasesManagement::RequestAsyncBuildIndex with NewRequest), cancelling any build already running for it and replacing the old index, and by default wait for it to finish. Run it after add_animation_asset_to_pose_search_database, remove_animation_asset_from_pose_search_database, set_pose_search_database_schema or a schema channel change, none of which rebuild the index; then test it with evaluate_pose_search_query. The index is derived data, not saved into the asset: nothing is saved and there is no undo step. A database that does not load, has no schema (set_pose_search_database_schema), or whose schema still has no finalized channels after a re-finalize in memory is an error before any build. status says what happened: built (success true), in_progress (success true when wait_for_completion is false, since the build was started; a build still running after a wait is a failure), or failed (success false: a database with no animation assets always fails, because the engine fails an empty index, and the message says so; any other failure is in LogPoseSearch). Repeating the call rebuilds again.
//   @param database_path - Asset path of the UPoseSearchDatabase, e.g. "/Game/Anim/PSD_Locomotion", as create_pose_search_database returns it (required).
//   @param wait_for_completion - true (default) blocks until the build ends, pumping the engine meanwhile, so large databases take a while; false returns at once, usually with status in_progress (or built when the index was already up to date).
//   @returns { database_path, schema_path, schema_cardinality, animation_asset_count, wait_for_completion, result: "Success"|"InProgress"|"Failed", status: "built"|"in_progress"|"failed", success, in_progress, failed, message }
TSharedPtr<FJsonObject> HandleBuildPoseSearchDatabaseIndex(const TSharedPtr<FJsonObject>& Params)
{
    FString DatabasePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("database_path"), DatabasePath)) { return Missing; }

    bool bWait = true;
    Params->TryGetBoolField(TEXT("wait_for_completion"), bWait);

    UPoseSearchDatabase* Database = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(DatabasePath, TEXT("UPoseSearchDatabase"), Database)) { return Error; }

    if (!Database->Schema)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("UPoseSearchDatabase '%s' has no Schema assigned"), *DatabasePath));
    }
    // SchemaCardinality is Transient (PoseSearchSchema.h) — a fresh load shows 0
    // even when the schema's Channels[] array is fully populated. Trigger
    // PostEditChange() to run the schema's PostEditChangeProperty override
    // (which calls the private Finalize() — PoseSearchSchema.cpp).
    // Database->Schema is `const TObjectPtr`, so we const_cast for the
    // non-const PostEditChange call.
    if (Database->Schema->SchemaCardinality <= 0)
    {
        const_cast<UPoseSearchSchema*>(Database->Schema.Get())->PostEditChange();
    }
    if (Database->Schema->SchemaCardinality <= 0)
    {
        // SchemaCardinality is only populated by Schema::Finalize(); if it's still 0
        // here, the schema's channel Finalize() reported an error or the skeleton's
        // root bone is missing. We refuse the build rather than spinning up an
        // async task that will fail at index time.
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("UPoseSearchSchema '%s' has no finalized channels (SchemaCardinality=0)"),
                *Database->Schema->GetPathName()));
    }

    using namespace UE::PoseSearch;

    // NewRequest kicks a fresh index build (cancels previous for this DB).
    // ContinueRequest ensures data is present without forcing a rebuild —
    // useful when the user just wants to ensure the DDC is warm. We always
    // pass NewRequest because build_pose_search_database_index is the
    // explicit "build now" verb; ContinueRequest is reserved for warm-on-demand.
    ERequestAsyncBuildFlag Flag = ERequestAsyncBuildFlag::NewRequest;
    if (bWait)
    {
        Flag |= ERequestAsyncBuildFlag::WaitForCompletion;
    }

    // When WaitForCompletion is set, this call drives the engine's
    // FTickableGameObject pumps inline (RequestAsyncBuildIndex spins the
    // task queue) — that's why the editor needs to be live. In the tests
    // they run on a fresh editor process so the pump is alive.
    const EAsyncBuildIndexResult Result = FAsyncPoseSearchDatabasesManagement::RequestAsyncBuildIndex(Database, Flag);

    const TCHAR* ResultStr = TEXT("Unknown");
    bool bSuccess = false;
    bool bInProgress = false;
    bool bFailed = false;
    switch (Result)
    {
    case EAsyncBuildIndexResult::Success:    ResultStr = TEXT("Success");    bSuccess    = true; break;
    case EAsyncBuildIndexResult::InProgress: ResultStr = TEXT("InProgress"); bInProgress = true; break;
    case EAsyncBuildIndexResult::Failed:     ResultStr = TEXT("Failed");     bFailed     = true; break;
    }

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("database_path"), DatabasePath);
    Obj->SetStringField(TEXT("schema_path"), Database->Schema->GetPathName());
    Obj->SetNumberField(TEXT("schema_cardinality"), Database->Schema->SchemaCardinality);
    Obj->SetNumberField(TEXT("animation_asset_count"), Database->GetNumAnimationAssets());
    Obj->SetBoolField(TEXT("wait_for_completion"), bWait);
    // Without waiting, a build still running is what was asked for: it was started. Waiting, only a built index is a
    // success -- a build still running after the wait is reported as the failure it is.
    const bool bStarted = bInProgress && !bWait;
    const bool bOutcome = bSuccess || bStarted;
    Obj->SetStringField(TEXT("result"), ResultStr);
    Obj->SetStringField(TEXT("status"), bSuccess ? TEXT("built") : (bInProgress ? TEXT("in_progress") : TEXT("failed")));
    Obj->SetBoolField(TEXT("success"), bOutcome);
    Obj->SetBoolField(TEXT("in_progress"), bInProgress);
    Obj->SetBoolField(TEXT("failed"), bFailed);
    FString FailureMessage;
    if (bSuccess)
    {
        Obj->SetStringField(TEXT("message"), TEXT("Index built successfully"));
    }
    else if (bStarted)
    {
        Obj->SetStringField(TEXT("message"),
            TEXT("Index build started and still in progress (wait_for_completion was false): call again with wait_for_completion true to wait for it"));
    }
    else if (bInProgress)
    {
        FailureMessage = TEXT("build_pose_search_database_index: the index build was still in progress after waiting for it");
        Obj->SetStringField(TEXT("message"), FailureMessage);
    }
    else
    {
        // The engine fails every build whose index comes out empty (FPoseSearchDatabaseAsyncCacheTask::Wait,
        // bFailedIndexing = SearchIndex.IsEmpty()) even while LogPoseSearch says "BuildIndex Succeeded": a database
        // without animation assets always lands here, so name that cause instead of sending the caller to the log.
        FailureMessage = Database->GetNumAnimationAssets() == 0
            ? FString(TEXT("build_pose_search_database_index: the database has no animation assets, and the engine fails a build whose index is empty; add some with add_animation_asset_to_pose_search_database first"))
            : FString(TEXT("build_pose_search_database_index: the index build failed (check LogPoseSearch)"));
        Obj->SetStringField(TEXT("message"), FailureMessage);
    }
    // The verdict measured above is the verdict EMITTED.
    return mcp_common::MakeOutcomeReply(Obj, bOutcome, FailureMessage);
}

// ---------------------------------------------------------------------------
// get_pose_search_database_info
// ---------------------------------------------------------------------------
// MCP:get_pose_search_database_info - Read a UPoseSearchDatabase without changing it: its schema path, search mode (BruteForce, PCAKDTree, VPTree or EventOnly), KD-tree neighbours, principal components, base cost bias and tags; every animation entry with its index, enabled flag, sampling range (0 to 0 means the whole asset) and asset path; and the schema's channels with class and weight. Use the entry index with remove_animation_asset_from_pose_search_database; for the schema's own settings and finalized channels use get_pose_search_schema_info; to search it at runtime use evaluate_pose_search_query. A database with no schema gives an empty schema_path and no channels rather than an error. schema_cardinality is not recomputed here, so it can read 0 for a schema loaded but not yet finalized (build_pose_search_database_index finalizes it). A path that does not load as a UPoseSearchDatabase is an error.
//   @renamed-from inspect_pose_search_database
//   @param database_path - Asset path of the UPoseSearchDatabase, e.g. "/Game/Anim/PSD_Locomotion", as create_pose_search_database returns it (required).
//   @returns { database_path, schema_path, pose_search_mode, kd_tree_query_num_neighbors, number_of_principal_components, base_cost_bias, tags, schema_cardinality, animation_asset_count, animation_assets[], channel_count, channels[] }
TSharedPtr<FJsonObject> HandleInspectPoseSearchDatabase(const TSharedPtr<FJsonObject>& Params)
{
    FString DatabasePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("database_path"), DatabasePath)) { return Missing; }

    UPoseSearchDatabase* Database = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(DatabasePath, TEXT("UPoseSearchDatabase"), Database)) { return Error; }

    // EPoseSearchMode -> string. Values map to the UENUM declaration
    // (PoseSearchDatabase.h) so callers can decode them safely.
    const TCHAR* ModeStr = TEXT("Unknown");
    switch (Database->PoseSearchMode)
    {
    case EPoseSearchMode::BruteForce: ModeStr = TEXT("BruteForce"); break;
    case EPoseSearchMode::PCAKDTree:  ModeStr = TEXT("PCAKDTree"); break;
    case EPoseSearchMode::VPTree:     ModeStr = TEXT("VPTree"); break;
    case EPoseSearchMode::EventOnly:  ModeStr = TEXT("EventOnly"); break;
    }

    // Tags: TArray<FName>. Mirror them as a JSON string array.
    TArray<TSharedPtr<FJsonValue>> TagsJson;
    TagsJson.Reserve(Database->Tags.Num());
    for (const FName& Tag : Database->Tags)
    {
        TagsJson.Add(MakeShared<FJsonValueString>(Tag.ToString()));
    }

    // DatabaseAnimationAssets (private UPROPERTY) — walk via the public
    // GetNumAnimationAssets / GetAnimationAsset / GetDatabaseAnimationAsset
    // getters (PoseSearchDatabase.h). GetDatabaseAnimationAsset
    // returns a const FPoseSearchDatabaseAnimationAsset* that exposes the
    // base getters bEnabled / GetSamplingRange() / GetAnimationAsset().
    TArray<TSharedPtr<FJsonValue>> AnimAssetsJson;
    const int32 NumAnimAssets = Database->GetNumAnimationAssets();
    AnimAssetsJson.Reserve(NumAnimAssets);
    for (int32 Idx = 0; Idx < NumAnimAssets; ++Idx)
    {
        const FPoseSearchDatabaseAnimationAsset* Entry = Database->GetDatabaseAnimationAsset(Idx);
        if (!Entry)
        {
            continue;
        }
        TSharedPtr<FJsonObject> EntryObj = MakeShared<FJsonObject>();
        EntryObj->SetNumberField(TEXT("index"), Idx);
        EntryObj->SetBoolField(TEXT("b_enabled"), Entry->IsEnabled());
        const FFloatInterval Range = Entry->GetSamplingRange();
        TSharedPtr<FJsonObject> RangeObj = MakeShared<FJsonObject>();
        RangeObj->SetNumberField(TEXT("min"), Range.Min);
        RangeObj->SetNumberField(TEXT("max"), Range.Max);
        EntryObj->SetObjectField(TEXT("sampling_range"), RangeObj);
        UObject* AnimAsset = Entry->GetAnimationAsset();
        EntryObj->SetStringField(TEXT("animation_asset_path"),
            AnimAsset ? AnimAsset->GetPathName() : FString());
        AnimAssetsJson.Add(MakeShared<FJsonValueObject>(EntryObj));
    }

    // Schema-side channel walk. Database->Schema may be null — we still
    // surface a clean payload with channel_count=0 in that case (honest).
    TArray<TSharedPtr<FJsonValue>> ChannelsJson;
    int32 SchemaCardinality = 0;
    if (Database->Schema)
    {
        SchemaCardinality = Database->Schema->SchemaCardinality;
        ChannelsJson = PoseSearch_ChannelsJson(Database->Schema);
    }

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("database_path"), DatabasePath);
    Obj->SetStringField(TEXT("schema_path"),
        Database->Schema ? Database->Schema->GetPathName() : FString());
    Obj->SetStringField(TEXT("pose_search_mode"), ModeStr);
    Obj->SetNumberField(TEXT("kd_tree_query_num_neighbors"), Database->KDTreeQueryNumNeighbors);
    Obj->SetNumberField(TEXT("number_of_principal_components"), Database->NumberOfPrincipalComponents);
    Obj->SetNumberField(TEXT("base_cost_bias"), Database->BaseCostBias);
    Obj->SetArrayField(TEXT("tags"), TagsJson);
    Obj->SetNumberField(TEXT("schema_cardinality"), SchemaCardinality);
    Obj->SetNumberField(TEXT("animation_asset_count"), NumAnimAssets);
    Obj->SetArrayField(TEXT("animation_assets"), AnimAssetsJson);
    Obj->SetNumberField(TEXT("channel_count"), ChannelsJson.Num());
    Obj->SetArrayField(TEXT("channels"), ChannelsJson);
    return mcp_common::MakeOkReply(Obj);
}

// ---------------------------------------------------------------------------
// Database animation-asset removal.
// ---------------------------------------------------------------------------

// MCP:remove_animation_asset_from_pose_search_database - Remove one FPoseSearchDatabaseAnimationAsset entry from a UPoseSearchDatabase by 0-based index (inverse of add_animation_asset_to_pose_search_database). Idempotent: an out-of-range index returns removed:false + note, not an error. removed is read back (new_count one below previous_count); false, or a failed save, makes success false. The database index is NOT rebuilt here -- run build_pose_search_database_index afterwards.
//   @param database_path - Full /Game/... asset path of the database.
//   @param animation_asset_index - 0-based index into DatabaseAnimationAssets[].
//   @returns { database_path, animation_asset_index, removed, previous_count, new_count }
//   NOTE (impl): wraps UPoseSearchDatabase::RemoveAnimationAssetAt(index).

TSharedPtr<FJsonObject> HandleRemoveAnimationAssetFromPoseSearchDatabase(const TSharedPtr<FJsonObject>& Params)
{
    FString DatabasePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("database_path"), DatabasePath)) { return Missing; }
    int32 AnimAssetIndex = INDEX_NONE;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredNumber(Params, TEXT("animation_asset_index"), AnimAssetIndex)) { return Missing; }
    UPoseSearchDatabase* Database = LoadObject<UPoseSearchDatabase>(nullptr, *DatabasePath);
    if (!Database)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("remove_animation_asset_from_pose_search_database: could not load UPoseSearchDatabase at %s"), *DatabasePath));
    }
    const int32 PrevCount = Database->GetNumAnimationAssets();
    if (AnimAssetIndex < 0 || AnimAssetIndex >= PrevCount)
    {
        TSharedPtr<FJsonObject> Resp = MakeShared<FJsonObject>();
        Resp->SetStringField(TEXT("database_path"), Database->GetPathName());
        Resp->SetNumberField(TEXT("animation_asset_index"), AnimAssetIndex);
        Resp->SetBoolField(TEXT("removed"), false);
        Resp->SetNumberField(TEXT("previous_count"), PrevCount);
        Resp->SetNumberField(TEXT("new_count"), PrevCount);
        Resp->SetStringField(TEXT("note"),
            FString::Printf(TEXT("animation_asset_index %d out of range [0, %d)"), AnimAssetIndex, PrevCount));
        return mcp_common::MakeNoChangeReply(Resp, TEXT("UPoseSearchDatabase::GetNumAnimationAssets holds no entry at that index"));
    }
    Database->Modify();
    Database->RemoveAnimationAssetAt(AnimAssetIndex);
    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Database->GetPackage(), Database, SaveError);
    // Read back: the database holds one entry less.
    const int32 NewCount = Database->GetNumAnimationAssets();
    const bool bRemoved = NewCount == PrevCount - 1;
    TSharedPtr<FJsonObject> Resp = MakeShared<FJsonObject>();
    Resp->SetStringField(TEXT("database_path"), Database->GetPathName());
    Resp->SetNumberField(TEXT("animation_asset_index"), AnimAssetIndex);
    Resp->SetBoolField(TEXT("removed"), bRemoved);
    Resp->SetNumberField(TEXT("previous_count"), PrevCount);
    Resp->SetNumberField(TEXT("new_count"), NewCount);
    mcp_common::AddSaveOutcome(Resp, bSaved, SaveError);
    return mcp_common::MakeOutcomeReply(Resp, bRemoved && bSaved,
        PoseSearch_EditError(bRemoved, TEXT("removed"), bSaved, TEXT("remove_animation_asset_from_pose_search_database")));
}

// ---------------------------------------------------------------------------
// Read side of create_pose_search_schema + db<->schema bind.
// ---------------------------------------------------------------------------

// MCP:get_pose_search_schema_info - Read-only walk of a UPoseSearchSchema's public fields + FinalizedChannels. An empty finalized_channels / is_finalized:false is NOT a bug in this tool: the schema only gets finalized by AddDefaultChannels() or by a PostEditChange() on it, so a freshly authored schema reports none until something triggers that.
//   @renamed-from inspect_pose_search_schema
//   @param schema_path - Asset path of the UPoseSearchSchema (required).
//   @returns { schema_path, sample_rate, schema_cardinality, number_of_permutations, permutations_sample_rate, permutations_time_offset, add_data_padding: bool, inject_additional_debug_channels: bool, draw_inject_additional_debug_channels: bool, roled_skeletons: [{ role_name, skeleton_path, mirror_table_path }], roled_skeleton_count, is_finalized: bool, channel_count, finalized_channels: [{ class, channel_name, weight }], note?: string } -- note only when is_finalized is false.
//   NOTE (impl): Finalize() itself is private — external callers must go through PostEditChange (PoseSearchSchema.cpp).
TSharedPtr<FJsonObject> HandleInspectPoseSearchSchema(const TSharedPtr<FJsonObject>& Params)
{
    FString SchemaPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("schema_path"), SchemaPath)) { return Missing; }

    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SchemaPath, TEXT("UPoseSearchSchema"), Schema)) { return Error; }

    // Roled skeletons (read-side mirror of the FPoseSearchRoledSkeleton list).
    // FPoseSearchRoledSkeleton fields are public: TObjectPtr<USkeleton> Skeleton,
    // TObjectPtr<UMirrorDataTable> MirrorDataTable, FName Role. The pointer-truthy
    // check uses operator bool on TObjectPtr (true iff the pointer is non-null).
    TArray<TSharedPtr<FJsonValue>> RoledSkeletonsJson;
    for (const FPoseSearchRoledSkeleton& RoledSkeleton : Schema->GetRoledSkeletons())
    {
        TSharedPtr<FJsonObject> RsObj = MakeShared<FJsonObject>();
        RsObj->SetStringField(TEXT("role_name"),
            RoledSkeleton.Role.IsNone() ? FString() : RoledSkeleton.Role.ToString());
        RsObj->SetStringField(TEXT("skeleton_path"),
            RoledSkeleton.Skeleton ? RoledSkeleton.Skeleton->GetPathName() : FString());
        RsObj->SetStringField(TEXT("mirror_table_path"),
            RoledSkeleton.MirrorDataTable ? RoledSkeleton.MirrorDataTable->GetPathName() : FString());
        RoledSkeletonsJson.Add(MakeShared<FJsonValueObject>(RsObj));
    }

    // Finalized channels (empty until Finalize() runs via AddDefaultChannels or PostEditChange).
    const TArray<TSharedPtr<FJsonValue>> ChannelsJson = PoseSearch_ChannelsJson(Schema);

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("schema_path"), SchemaPath);
    Obj->SetNumberField(TEXT("sample_rate"), Schema->SampleRate);
    Obj->SetNumberField(TEXT("schema_cardinality"), Schema->SchemaCardinality);
    Obj->SetNumberField(TEXT("number_of_permutations"), Schema->NumberOfPermutations);
    Obj->SetNumberField(TEXT("permutations_sample_rate"), Schema->PermutationsSampleRate);
    Obj->SetNumberField(TEXT("permutations_time_offset"), Schema->PermutationsTimeOffset);
    Obj->SetBoolField(TEXT("add_data_padding"), Schema->bAddDataPadding);
    Obj->SetBoolField(TEXT("inject_additional_debug_channels"), Schema->bInjectAdditionalDebugChannels);
    Obj->SetBoolField(TEXT("draw_inject_additional_debug_channels"), Schema->bDrawInjectAdditionalDebugChannels);
    Obj->SetArrayField(TEXT("roled_skeletons"), RoledSkeletonsJson);
    Obj->SetNumberField(TEXT("roled_skeleton_count"), RoledSkeletonsJson.Num());
    Obj->SetBoolField(TEXT("is_finalized"), ChannelsJson.Num() > 0 || Schema->SchemaCardinality > 0);
    Obj->SetNumberField(TEXT("channel_count"), ChannelsJson.Num());
    Obj->SetArrayField(TEXT("finalized_channels"), ChannelsJson);
    if (!Obj->GetBoolField(TEXT("is_finalized")))
    {
        Obj->SetStringField(TEXT("note"),
            TEXT("FinalizedChannels is empty; schema has not been Finalized yet (call add_pose_search_channel_to_schema or PostEditChange)."));
    }
    return mcp_common::MakeOkReply(Obj);
}

// MCP:set_pose_search_database_schema - Bind a UPoseSearchSchema to a UPoseSearchDatabase (assigns the Schema field). Use it right after creating a database with no schema, or to rebind an existing one; a database without a schema cannot be indexed.
//   @param database_path - Asset path of the UPoseSearchDatabase (required).
//   @param schema_path - Asset path of the UPoseSearchSchema to bind (required).
//   @returns { database_path, previous_schema_path, new_schema_path, changed: bool, saved: bool }
//   NOTE (impl): the Schema UPROPERTY on UPoseSearchDatabase is public (PoseSearchDatabase.h, TObjectPtr<const UPoseSearchSchema>), so a direct assignment compiles.
TSharedPtr<FJsonObject> HandleSetPoseSearchDatabaseSchema(const TSharedPtr<FJsonObject>& Params)
{
    FString DatabasePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("database_path"), DatabasePath)) { return Missing; }
    FString SchemaPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("schema_path"), SchemaPath)) { return Missing; }

    UPoseSearchDatabase* Database = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(DatabasePath, TEXT("UPoseSearchDatabase"), Database)) { return Error; }
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SchemaPath, TEXT("UPoseSearchSchema"), Schema)) { return Error; }

    const FString PreviousSchemaPath = Database->Schema ? Database->Schema->GetPathName() : FString();
    const bool bChanged = PreviousSchemaPath != Schema->GetPathName();

    Database->Modify();
    Database->Schema = Schema;
    Database->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Database->GetPackage(), Database, SaveError);

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("database_path"), DatabasePath);
    Obj->SetStringField(TEXT("previous_schema_path"), PreviousSchemaPath);
    Obj->SetStringField(TEXT("new_schema_path"), Schema->GetPathName());
    Obj->SetBoolField(TEXT("changed"), bChanged);
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("set_pose_search_database_schema"), SaveError);
}
// ---------------------------------------------------------------------------
// One reflective setter over the scalar UPROPERTY fields of UPoseSearchSchema:
// each is a flat UPROPERTY that FJsonObjectConverter converts by reflection, so
// one staged-write handler (model: HandleSetSoundWaveProperties) covers them all.
// The object-ref and keyed fields (skeleton / mirror_data_table / role) cannot
// go through the flat merge and have dedicated handlers below.
// ---------------------------------------------------------------------------

namespace
{
    // Loads the UPoseSearchSchema at the required "asset_path" into OutSchema: null when it loads, else the error
    // reply. The reflective setter and the object-ref / role setters all address the schema this way.
    TSharedPtr<FJsonObject> PoseSearch_ReadSchema(const TSharedPtr<FJsonObject>& Params, UPoseSearchSchema*& OutSchema)
    {
        FString SchemaPath;
        if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("asset_path"), SchemaPath)) { return Missing; }
        return AnimAssetUtils::LoadOrError(SchemaPath, TEXT("UPoseSearchSchema"), OutSchema);
    }

    // The values of one properties object staged for a write into an object: each converted into a copy of the current
    // value of the property its key names. The copies are freed with it.
    struct FPoseSearchStagedProperties
    {
        TArray<TPair<FProperty*, void*>> Values;

        FPoseSearchStagedProperties() = default;
        FPoseSearchStagedProperties(const FPoseSearchStagedProperties&) = delete;
        FPoseSearchStagedProperties& operator=(const FPoseSearchStagedProperties&) = delete;
        ~FPoseSearchStagedProperties()
        {
            for (const TPair<FProperty*, void*>& Value : Values)
            {
                Value.Key->DestroyAndFreeValue(Value.Value);
            }
        }
    };

    // Value, a value of Property, clamped to Property's ClampMin/ClampMax meta, which FJsonObjectConverter ignores:
    // what mcp_common::ClampNumericByMeta does to each property of a container.
    void PoseSearch_ClampToMeta(const FProperty& Property, void* Value)
    {
        const FNumericProperty* Numeric = CastField<FNumericProperty>(&Property);
        const bool bHasMin = Property.HasMetaData(TEXT("ClampMin"));
        const bool bHasMax = Property.HasMetaData(TEXT("ClampMax"));
        if (!Numeric || (!bHasMin && !bHasMax))
        {
            return;
        }
        if (Numeric->IsFloatingPoint())
        {
            double Number = Numeric->GetFloatingPointPropertyValue(Value);
            if (bHasMin) { Number = FMath::Max(Number, FCString::Atod(*Property.GetMetaData(TEXT("ClampMin")))); }
            if (bHasMax) { Number = FMath::Min(Number, FCString::Atod(*Property.GetMetaData(TEXT("ClampMax")))); }
            Numeric->SetFloatingPointPropertyValue(Value, Number);
        }
        else if (Numeric->IsInteger())
        {
            int64 Number = Numeric->GetSignedIntPropertyValue(Value);
            if (bHasMin) { Number = FMath::Max<int64>(Number, FCString::Atoi64(*Property.GetMetaData(TEXT("ClampMin")))); }
            if (bHasMax) { Number = FMath::Min<int64>(Number, FCString::Atoi64(*Property.GetMetaData(TEXT("ClampMax")))); }
            Numeric->SetIntPropertyValue(Value, Number);
        }
    }

    // What Value must be for Property when it is not that, else empty. FJsonObjectConverter reads a number or a bool
    // out of any JSON value without an error -- a string that is not a number becomes 0, any string a bool -- so
    // those kinds are checked here; the converter refuses a wrong kind for the others itself.
    FString PoseSearch_ExpectedJsonKind(const FProperty& Property, const FJsonValue& Value)
    {
        if (Property.ArrayDim != 1)
        {
            return FString();
        }
        const FNumericProperty* Numeric = CastField<FNumericProperty>(&Property);
        if (CastField<FEnumProperty>(&Property) || (Numeric && Numeric->IsEnum()))
        {
            return Value.Type == EJson::String || Value.Type == EJson::Number ? FString() : FString(TEXT("an enum name"));
        }
        if (Numeric)
        {
            const bool bNumber = Value.Type == EJson::Number || (Value.Type == EJson::String && Value.AsString().IsNumeric());
            return bNumber ? FString() : FString(TEXT("a number"));
        }
        if (CastField<FBoolProperty>(&Property))
        {
            return Value.Type == EJson::Boolean ? FString() : FString(TEXT("true or false"));
        }
        return FString();
    }

    // Stages every key of Json for a write into Object, before anything is written (Param names the param in the
    // errors). Null when each key names a property of Object's class -- matched case-insensitively, as
    // FJsonObjectConverter matches them -- that is neither deprecated nor holds instanced subobjects (the staging
    // conversion would create those outside Object), holds a value of its kind (PoseSearch_ExpectedJsonKind), and the
    // value converts; it is then clamped (PoseSearch_ClampToMeta). Else the error reply naming the key, with nothing
    // changed: merging into Object directly would skip a key that names no property without a word, and stop at
    // the first value that does not convert with the keys before it already written.
    TSharedPtr<FJsonObject> PoseSearch_StageProperties(const FJsonObject& Json, UObject& Object, const TCHAR* Param,
        FPoseSearchStagedProperties& OutStaged)
    {
        const UClass* Class = Object.GetClass();
        auto IsWritable = [](const FProperty& Property)
        {
            return !Property.HasAnyPropertyFlags(
                CPF_Deprecated | CPF_InstancedReference | CPF_ContainsInstancedReference | CPF_PersistentInstance);
        };
        for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Json.Values)
        {
            FProperty* Property = nullptr;
            for (TFieldIterator<FProperty> It(Class); It && !Property; ++It)
            {
                if (Class->GetAuthoredNameForField(*It).Equals(Pair.Key, ESearchCase::IgnoreCase))
                {
                    Property = *It;
                }
            }
            if (!Property || !IsWritable(*Property))
            {
                TArray<FString> Names;
                for (TFieldIterator<FProperty> It(Class); It; ++It)
                {
                    if (IsWritable(**It))
                    {
                        Names.Add(Class->GetAuthoredNameForField(*It));
                    }
                }
                const FString Problem = Property
                    ? FString::Printf(TEXT("names %s, which is deprecated or holds instanced subobjects and is not written here"), *Property->GetName())
                    : FString::Printf(TEXT("names no property of %s"), *Class->GetName());
                return mcp_common::MakeErrorReply(FString::Printf(
                    TEXT("%s key '%s' %s; nothing was changed. Writable properties (keys match them case-insensitively): %s"),
                    Param, *Pair.Key, *Problem, *FString::Join(Names, TEXT(", "))));
            }
            if (!Pair.Value.IsValid() || Pair.Value->IsNull())
            {
                return mcp_common::MakeErrorReply(FString::Printf(
                    TEXT("%s.%s is null: give it a value or leave the key out; nothing was changed."), Param, *Pair.Key));
            }
            const FString Expected = PoseSearch_ExpectedJsonKind(*Property, *Pair.Value);
            if (!Expected.IsEmpty())
            {
                return mcp_common::MakeErrorReply(FString::Printf(TEXT("%s.%s must be %s for %s (%s); nothing was changed."),
                    Param, *Pair.Key, *Expected, *Property->GetName(), *Property->GetCPPType()));
            }
            void* Value = Property->AllocateAndInitializeValue();
            OutStaged.Values.Emplace(Property, Value);
            Property->CopyCompleteValue(Value, Property->ContainerPtrToValuePtr<void>(&Object));
            FText Reason;
            if (!FJsonObjectConverter::JsonValueToUProperty(Pair.Value, Property, Value, 0, 0, false, &Reason))
            {
                return mcp_common::MakeErrorReply(FString::Printf(
                    TEXT("%s.%s does not convert to %s (%s): %s; nothing was changed."), Param, *Pair.Key,
                    *Property->GetName(), *Property->GetCPPType(), *Reason.ToString().Replace(TEXT("\n"), TEXT(" "))));
            }
            PoseSearch_ClampToMeta(*Property, Value);
        }
        return nullptr;
    }

    // Whether Object holds Value, a value of Property, in every element of it.
    bool PoseSearch_HoldsValue(const FProperty& Property, const UObject& Object, const void* Value)
    {
        for (int32 Index = 0; Index < Property.ArrayDim; ++Index)
        {
            if (!Property.Identical(Property.ContainerPtrToValuePtr<void>(&Object, Index),
                    static_cast<const uint8*>(Value) + Index * Property.GetElementSize(), PPF_None))
            {
                return false;
            }
        }
        return true;
    }

    // Exchanges the value of Property that Object holds with Value, a value of Property.
    void PoseSearch_SwapValue(const FProperty& Property, UObject& Object, void* Value)
    {
        void* Held = Property.ContainerPtrToValuePtr<void>(&Object);
        void* Previous = Property.AllocateAndInitializeValue();
        Property.CopyCompleteValue(Previous, Held);
        Property.CopyCompleteValue(Held, Value);
        Property.CopyCompleteValue(Value, Previous);
        Property.DestroyAndFreeValue(Previous);
    }
}

// MCP:set_pose_search_schema_properties - Write scalar UPROPERTYs of a PoseSearchSchema asset (SampleRate, permutations, padding, DataPreprocessor...), clamp them to ClampMin/ClampMax, re-finalize the schema and save; set_properties neither clamps nor saves. changed says whether any written value differs from what the schema held. Keys match property names case-insensitively; an empty object, a key that names no property (the error lists them), Channels or another instanced or deprecated property, a null value, or a value of the wrong kind or that does not convert is an error and nothing changes. Skeleton, mirror table, role: set_pose_search_schema_* tools.
//   @retired set_properties - object_path=<schema>, properties with the engine names, clamp=true, save=true
//   @param asset_path - Asset path of the target UPoseSearchSchema (required).
//   @param properties - Object of UPoseSearchSchema UPROPERTY fields to merge; keys are the C++ property NAMES (case-insensitive), absent keys untouched. Covers: SampleRate(int, ClampMin=1 ClampMax=240), bAddDataPadding(bool), bInjectAdditionalDebugChannels(bool), bDrawInjectAdditionalDebugChannels(bool), NumberOfPermutations(int, ClampMin=1), PermutationsSampleRate(int, ClampMin=1 ClampMax=240), PermutationsTimeOffset(float), DataPreprocessor(enum name: None/Normalize/NormalizeOnlyByDeviation/NormalizeWithCommonSchema). Object-refs (skeleton, mirror_data_table) and the role tag are set via their dedicated commands, not here. An empty object, a key that names no property (or a deprecated one, or one holding instanced subobjects such as Channels), a null value or a value that does not convert is an error and nothing is changed.
//   @returns { asset_path, asset_class, settings, applied_keys, changed, saved, save_error? }
TSharedPtr<FJsonObject> HandleSetPoseSearchSchemaProperties(const TSharedPtr<FJsonObject>& Params)
{
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = PoseSearch_ReadSchema(Params, Schema)) { return Error; }

    const TSharedPtr<FJsonObject>* PropertiesJsonPtr = nullptr;
    if (!Params->TryGetObjectField(TEXT("properties"), PropertiesJsonPtr) || !PropertiesJsonPtr || !PropertiesJsonPtr->IsValid())
    {
        return mcp_common::MakeErrorReply(TEXT("Missing required parameter: properties (object)"));
    }
    const TSharedPtr<FJsonObject>& PropertiesJson = *PropertiesJsonPtr;
    if (PropertiesJson->Values.Num() == 0)
    {
        return mcp_common::MakeErrorReply(TEXT("properties is empty: give at least one property to set; nothing was changed."));
    }

    // Every key is staged before the first write, so a call that fails changes nothing. The 8 covered fields are all
    // plain scalar/bool/enum UPROPERTYs (NOT uint8:1 bitfields), and the DataPreprocessor enum decodes by name.
    FPoseSearchStagedProperties Staged;
    if (TSharedPtr<FJsonObject> Refused = PoseSearch_StageProperties(*PropertiesJson, *Schema, TEXT("properties"), Staged))
    {
        return Refused;
    }

    // The staged values go into the schema and the values it held into the staging buffers, so changed below
    // compares the schema after the write (and its Finalize) with what it held before.
    Schema->Modify();
    for (const TPair<FProperty*, void*>& Value : Staged.Values)
    {
        PoseSearch_SwapValue(*Value.Key, *Schema, Value.Value);
    }

    // PostEditChange runs the schema's WITH_EDITOR PostEditChangeProperty
    // override (PoseSearchSchema.cpp), which calls the private Finalize().
    // Required after changing bAddDataPadding / DataPreprocessor / permutations
    // (the same external-Finalize path the create/add-channel handlers use).
    Schema->PostEditChange();

    bool bChanged = false;
    for (const TPair<FProperty*, void*>& Value : Staged.Values)
    {
        bChanged = bChanged || !PoseSearch_HoldsValue(*Value.Key, *Schema, Value.Value);
    }

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    // Echo the persisted properties back via reflection, plus the applied keys.
    TSharedPtr<FJsonObject> SettingsOut = mcp_common::StructToJson(
        UPoseSearchSchema::StaticClass(), Schema, 0, 0);

    TArray<TSharedPtr<FJsonValue>> AppliedKeys;
    for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : PropertiesJson->Values)
    {
        AppliedKeys.Add(MakeShared<FJsonValueString>(Pair.Key));
    }

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("asset_path"), Schema->GetPathName());
    Obj->SetStringField(TEXT("asset_class"), Schema->GetClass()->GetName());
    Obj->SetObjectField(TEXT("settings"), SettingsOut);
    Obj->SetArrayField(TEXT("applied_keys"), AppliedKeys);
    Obj->SetBoolField(TEXT("changed"), bChanged);
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("set_pose_search_schema_properties"), SaveError);
}

// MCP:set_pose_search_schema_skeleton - Bind (or rebind) the USkeleton, and optionally the UMirrorDataTable, of the schema's FPoseSearchRoledSkeleton entry under `role`; with a new role it appends a second character's entry to a multi-character schema. Idempotent by role: if an entry already exists under that role its skeleton is REPLACED (and its mirror table when mirror_data_table_path is given), already_existed true; otherwise one entry is appended for that role, added true. Other roles are never touched, and no duplicate role entry is ever pushed.
//   @param asset_path - Asset path of the UPoseSearchSchema to edit (required).
//   @param skeleton_path - Asset path of the USkeleton to bind under the given role (required).
//   @param role - Role name (FName) identifying the FPoseSearchRoledSkeleton entry within a multi-character schema (optional; empty = default role).
//   @param mirror_data_table_path - Optional. Asset path of a UMirrorDataTable to bind under the role: given to the new entry, or written on the existing one. Omitted or empty: a new entry gets none and an existing entry keeps its table. A path that does not load as a UMirrorDataTable is an error and nothing is written.
//   @returns { asset_path, role, previous_skeleton_path, new_skeleton_path, previous_mirror_data_table_path, mirror_data_table_path, roled_skeleton_count, added, already_existed, changed, saved }
TSharedPtr<FJsonObject> HandleSetPoseSearchSchemaSkeleton(const TSharedPtr<FJsonObject>& Params)
{
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = PoseSearch_ReadSchema(Params, Schema)) { return Error; }

    FString SkeletonPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath)) { return Missing; }
    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(SkeletonPath, TEXT("USkeleton"), Skeleton)) { return Error; }

    FString RoleStr;
    Params->TryGetStringField(TEXT("role"), RoleStr);
    const FName Role(*RoleStr); // empty -> default role via AddSkeleton's default arg

    // Optional mirror table: empty = none for a new entry, untouched for an existing one.
    // A non-empty path that fails to resolve is an honest error, not a silent skip.
    FString MirrorTablePath;
    Params->TryGetStringField(TEXT("mirror_data_table_path"), MirrorTablePath);
    UMirrorDataTable* MirrorTable = nullptr;
    if (!MirrorTablePath.IsEmpty())
    {
        if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(MirrorTablePath, TEXT("UMirrorDataTable"), MirrorTable)) { return Error; }
    }

    const FString PreviousSkeletonPath = Schema->GetSkeleton(Role) ? Schema->GetSkeleton(Role)->GetPathName() : FString();
    FString PreviousMirrorPath;

    Schema->Modify();
    // AddSkeleton always APPENDS an entry (PoseSearchSchema.cpp, no dedupe), so the role's entry is edited
    // in place and AddSkeleton runs only for a role that has none yet.
    FPoseSearchRoledSkeleton* Entry = Schema->GetRoledSkeleton(Role);
    const bool bAlreadyExisted = Entry != nullptr;
    if (Entry)
    {
        PreviousMirrorPath = Entry->MirrorDataTable ? Entry->MirrorDataTable->GetPathName() : FString();
        Entry->Skeleton = Skeleton;
        if (MirrorTable)
        {
            Entry->MirrorDataTable = MirrorTable;
        }
    }
    else
    {
        Schema->AddSkeleton(Skeleton, MirrorTable, Role);
    }
    // PostEditChange re-Finalizes the schema against the (possibly larger) roled-skeleton set.
    Schema->PostEditChange();
    Schema->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("asset_path"), Schema->GetPathName());
    Obj->SetStringField(TEXT("role"), RoleStr);
    Obj->SetStringField(TEXT("previous_skeleton_path"), PreviousSkeletonPath);
    Obj->SetStringField(TEXT("new_skeleton_path"), Skeleton->GetPathName());
    const FPoseSearchRoledSkeleton* After = Schema->GetRoledSkeleton(Role);
    const FString MirrorAfterPath = (After && After->MirrorDataTable) ? After->MirrorDataTable->GetPathName() : FString();
    Obj->SetStringField(TEXT("previous_mirror_data_table_path"), PreviousMirrorPath);
    Obj->SetStringField(TEXT("mirror_data_table_path"), MirrorAfterPath);
    Obj->SetNumberField(TEXT("roled_skeleton_count"), Schema->GetRoledSkeletons().Num());
    Obj->SetBoolField(TEXT("added"), !bAlreadyExisted);
    Obj->SetBoolField(TEXT("already_existed"), bAlreadyExisted);
    Obj->SetBoolField(TEXT("changed"), !bAlreadyExisted || PreviousSkeletonPath != Skeleton->GetPathName()
        || PreviousMirrorPath != MirrorAfterPath);
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("set_pose_search_schema_skeleton"), SaveError);
}

// MCP:set_pose_search_schema_mirror_data_table - Bind (or rebind) the UMirrorDataTable of the schema's FPoseSearchRoledSkeleton entry under `role` (default role when omitted). Refused when no entry has that role.
//   @param asset_path - Asset path of the UPoseSearchSchema to edit (required).
//   @param mirror_data_table_path - Asset path of the UMirrorDataTable to bind under the given role (required).
//   @param role - Role name (FName) identifying the FPoseSearchRoledSkeleton entry within a multi-character schema (optional; empty = default role).
//   @returns { asset_path, role, previous_mirror_data_table_path, new_mirror_data_table_path, changed, saved }
TSharedPtr<FJsonObject> HandleSetPoseSearchSchemaMirrorDataTable(const TSharedPtr<FJsonObject>& Params)
{
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = PoseSearch_ReadSchema(Params, Schema)) { return Error; }

    FString MirrorTablePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("mirror_data_table_path"), MirrorTablePath)) { return Missing; }

    FString RoleStr;
    Params->TryGetStringField(TEXT("role"), RoleStr);
    const FName Role(*RoleStr);
    FPoseSearchRoledSkeleton* Entry = Schema->GetRoledSkeleton(Role);
    if (!Entry)
    {
        return mcp_common::MakeErrorReply(FString::Printf(
            TEXT("No roled skeleton under role '%s': bind one first (set_pose_search_schema_skeleton)"),
            *RoleStr));
    }

    UMirrorDataTable* MirrorTable = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(MirrorTablePath, TEXT("UMirrorDataTable"), MirrorTable)) { return Error; }

    const FString PreviousPath = Entry->MirrorDataTable ? Entry->MirrorDataTable->GetPathName() : FString();

    // Edited in place: AddSkeleton always APPENDS an entry.
    Schema->Modify();
    Entry->MirrorDataTable = MirrorTable;
    Schema->PostEditChange();
    Schema->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("asset_path"), Schema->GetPathName());
    Obj->SetStringField(TEXT("role"), RoleStr);
    Obj->SetStringField(TEXT("previous_mirror_data_table_path"), PreviousPath);
    Obj->SetStringField(TEXT("new_mirror_data_table_path"), MirrorTable->GetPathName());
    Obj->SetBoolField(TEXT("changed"), PreviousPath != MirrorTable->GetPathName());
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("set_pose_search_schema_mirror_data_table"), SaveError);
}

// MCP:set_pose_search_schema_role - Rename the role (FName) of the schema's FPoseSearchRoledSkeleton entry under role_from (default role when omitted). Refused when new_role is already taken by another entry.
//   @param asset_path - Asset path of the UPoseSearchSchema to edit (required).
//   @param new_role - New role name (FName) to assign to the entry, identifying it within a multi-character schema (required).
//   @param role_from - Existing role name (FName) of the FPoseSearchRoledSkeleton entry to rename (optional; empty = default role).
//   @returns { asset_path, previous_role, new_role, changed, saved }
TSharedPtr<FJsonObject> HandleSetPoseSearchSchemaRole(const TSharedPtr<FJsonObject>& Params)
{
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = PoseSearch_ReadSchema(Params, Schema)) { return Error; }

    FString NewRoleStr;
    if (!Params->TryGetStringField(TEXT("new_role"), NewRoleStr) || NewRoleStr.IsEmpty())
    {
        return mcp_common::MakeErrorReply(
            TEXT("Missing required parameter: new_role (FName)"));
    }
    const FName NewRole(*NewRoleStr);

    FString RoleFromStr;
    Params->TryGetStringField(TEXT("role_from"), RoleFromStr);
    const FName RoleFrom(*RoleFromStr);

    FPoseSearchRoledSkeleton* Existing = Schema->GetRoledSkeleton(RoleFrom);
    if (!Existing)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("No FPoseSearchRoledSkeleton under role '%s' to rename"), *RoleFromStr));
    }
    if (RoleFrom != NewRole && Schema->GetRoledSkeleton(NewRole))
    {
        return mcp_common::MakeErrorReply(FString::Printf(
            TEXT("Role '%s' is already taken by another roled skeleton; remove it first (remove_pose_search_roled_skeleton)"),
            *NewRoleStr));
    }

    // Renamed in place: AddSkeleton always APPENDS an entry.
    Schema->Modify();
    Existing->Role = NewRole;
    Schema->PostEditChange();
    Schema->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("asset_path"), Schema->GetPathName());
    Obj->SetStringField(TEXT("previous_role"), RoleFromStr);
    Obj->SetStringField(TEXT("new_role"), NewRoleStr);
    Obj->SetBoolField(TEXT("changed"), RoleFrom != NewRole);
    return mcp_common::MakeSavedReply(Obj, bSaved, TEXT("set_pose_search_schema_role"), SaveError);
}

// ---------------------------------------------------------------------------
// Roled-skeleton list CRUD (multi-character schemas).
//
// A UPoseSearchSchema owns TArray<FPoseSearchRoledSkeleton> Skeletons (PRIVATE
// UPROPERTY). One entry per animation Role; single-character schemas have the
// lone default-role entry. set_pose_search_schema_skeleton (append for a new role)
// and remove_pose_search_roled_skeleton are the append/erase inverses on that list
// — the roled-skeleton peers of add/remove_pose_search_channel_from_schema.
//
//   FPoseSearchRoledSkeleton { TObjectPtr<USkeleton> Skeleton;
//       TObjectPtr<UMirrorDataTable> MirrorDataTable; FName Role; } (public fields).
//   Public read getters: GetRoledSkeleton(FName) -> const entry* (null if absent),
//   GetRoledSkeletons() -> const TArray&. Append: AddSkeleton(USkeleton*,
//   UMirrorDataTable* = nullptr, const FName& Role) (POSESEARCH_API).
//
// GOTCHA (AddSkeleton does NOT dedupe): it is a pure append (UE 5.8 source:
//   PoseSearchSchema.cpp::AddSkeleton emplaces unconditionally), so
//   set_pose_search_schema_skeleton looks up GetRoledSkeleton(role) first and edits
//   that entry in place — otherwise a second call would push a duplicate role entry.
// GOTCHA (no public RemoveSkeleton): remove resizes the private Skeletons array
//   by reflection (FArrayProperty + FScriptArrayHelper::RemoveValues), the same
//   private-array-resize idiom as remove_pose_search_channel_from_schema.
// Both re-Finalize via PostEditChange (schema cardinality/derived data depend on
//   the roled-skeleton set) and are WITH_EDITOR-gated (Finalize is editor-only).
// ---------------------------------------------------------------------------

// MCP:remove_pose_search_roled_skeleton - Remove one roled skeleton entry (FPoseSearchRoledSkeleton: a role name bound to a USkeleton and optional mirror table) from a UPoseSearchSchema, chosen by role or by index, in one undo step; the schema is then re-finalized (PostEditChange), which can change its finalized channels, and saved. Use it to drop a character from a multi-character schema; it is the inverse of set_pose_search_schema_skeleton with a new role. To swap the skeleton of a role use set_pose_search_schema_skeleton, to rename a role set_pose_search_schema_role, and list the entries with get_pose_search_schema_info. Idempotent by role: no matching entry (or an index out of range) is a success with removed=false, already_absent=true, saved=false and a note, and nothing is written; by index a repeat removes the next entry, since indices shift. Passing both or neither selector, or a schema that does not load, is an error. Rebuild databases on the schema with build_pose_search_database_index afterwards. removed is read back (roled_skeleton_count one below previous_count); false, or a failed save (always while PIE runs, saved=false and save_error), makes success false.
//   @param asset_path - UPoseSearchSchema asset as a package or object path, e.g. "/Game/MotionMatching/PSS_Interaction" (required).
//   @param role - Role name of the entry to remove, compared as an FName (case ignored), e.g. "Defender"; an empty string means the default (None) role. Give this OR skeleton_index.
//   @param skeleton_index - 0-based index of the entry in the schema's roled-skeleton list, in get_pose_search_schema_info order. Give this OR role.
//   @returns { asset_path, role, skeleton_index, removed_skeleton_path, roled_skeleton_count, previous_count, removed, already_absent, saved, save_error?, note? }
//   NOTE (impl): UPoseSearchSchema exposes no public RemoveSkeleton, so the private Skeletons TArray is resized by
//   reflection (FScriptArrayHelper::RemoveValues) — the same idiom as remove_pose_search_channel_from_schema —
//   then re-Finalized via PostEditChange.
TSharedPtr<FJsonObject> HandleRemovePoseSearchRoledSkeleton(const TSharedPtr<FJsonObject>& Params)
{
    UPoseSearchSchema* Schema = nullptr;
    if (TSharedPtr<FJsonObject> Error = PoseSearch_ReadSchema(Params, Schema)) { return Error; }

    // Selector: exactly one of role / skeleton_index. Empty-string role is legal
    // (the default/None role), so presence — not emptiness — decides role mode.
    FString RoleStr;
    const bool bHasRole = Params->TryGetStringField(TEXT("role"), RoleStr);
    int32 SkeletonIndex = INDEX_NONE;
    const bool bHasIndex = Params->TryGetNumberField(TEXT("skeleton_index"), SkeletonIndex);
    if (bHasRole == bHasIndex)
    {
        return mcp_common::MakeErrorReply(
            TEXT("Provide exactly one of role (FName) or skeleton_index (0-based)"));
    }

    // The source-of-truth Skeletons array (TArray<FPoseSearchRoledSkeleton>) is a
    // PRIVATE UPROPERTY (PoseSearchSchema.h) fed by AddSkeleton; there is no public
    // RemoveSkeleton, so we resize it by reflection via FScriptArrayHelper — same
    // idiom as remove_pose_search_channel_from_schema. RemoveValues destructs the
    // erased struct element (its TObjectPtr members) through the property reflection.
    FArrayProperty* SkeletonsProp = FindFProperty<FArrayProperty>(
        UPoseSearchSchema::StaticClass(), TEXT("Skeletons"));
    if (!SkeletonsProp)
    {
        return mcp_common::MakeErrorReply(
            TEXT("UPoseSearchSchema::Skeletons property not found (engine layout changed)"));
    }
    FScriptArrayHelper Helper(SkeletonsProp, SkeletonsProp->ContainerPtrToValuePtr<void>(Schema));
    const int32 PreviousCount = Helper.Num();

    // Resolve the concrete index to remove. Index mode: use it directly (range
    // checked below). Role mode: scan GetRoledSkeletons() for the matching Role.
    int32 RemoveIndex = INDEX_NONE;
    const FName Role(*RoleStr);
    if (bHasIndex)
    {
        if (SkeletonIndex >= 0 && SkeletonIndex < PreviousCount)
        {
            RemoveIndex = SkeletonIndex;
        }
    }
    else
    {
        const TArray<FPoseSearchRoledSkeleton>& RoledSkeletons = Schema->GetRoledSkeletons();
        for (int32 Idx = 0; Idx < RoledSkeletons.Num(); ++Idx)
        {
            if (RoledSkeletons[Idx].Role == Role)
            {
                RemoveIndex = Idx;
                break;
            }
        }
    }

    // Idempotent: no matching entry (out-of-range index, or no entry under the
    // requested role) => removed=false + already_absent=true, no write/save.
    if (RemoveIndex == INDEX_NONE)
    {
        TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
        Obj->SetStringField(TEXT("asset_path"), Schema->GetPathName());
        Obj->SetStringField(TEXT("role"), bHasRole ? RoleStr : FString());
        Obj->SetNumberField(TEXT("skeleton_index"), bHasIndex ? SkeletonIndex : -1);
        Obj->SetStringField(TEXT("removed_skeleton_path"), FString());
        Obj->SetNumberField(TEXT("roled_skeleton_count"), PreviousCount);
        Obj->SetNumberField(TEXT("previous_count"), PreviousCount);
        Obj->SetBoolField(TEXT("removed"), false);
        Obj->SetBoolField(TEXT("already_absent"), true);
        Obj->SetBoolField(TEXT("saved"), false);
        Obj->SetStringField(TEXT("note"), TEXT("no roled skeleton matches; nothing removed, nothing saved"));
        return mcp_common::MakeNoChangeReply(Obj, bHasIndex
            ? TEXT("FScriptArrayHelper::Num of UPoseSearchSchema::Skeletons is at most skeleton_index")
            : TEXT("UPoseSearchSchema::GetRoledSkeletons holds no entry with that role"));
    }

    // Capture the removed skeleton's path (via the public getter) before erasing.
    const TArray<FPoseSearchRoledSkeleton>& RoledSkeletonsView = Schema->GetRoledSkeletons();
    const FString RemovedSkeletonPath =
        RoledSkeletonsView[RemoveIndex].Skeleton
            ? RoledSkeletonsView[RemoveIndex].Skeleton->GetPathName()
            : FString();

    Schema->Modify();

    // Resize Skeletons via reflection (destructs the erased entry's TObjectPtrs).
    Helper.RemoveValues(RemoveIndex, 1);

    // PostEditChange -> WITH_EDITOR Finalize() rebuilds derived data against the
    // now-shorter roled-skeleton set (same external-Finalize path as the peers).
    Schema->PostEditChange();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Schema->GetPackage(), Schema, SaveError);

    // Read back: the schema holds one roled skeleton less.
    const int32 NewCount = Schema->GetRoledSkeletons().Num();
    const bool bRemoved = NewCount == PreviousCount - 1;
    TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
    Obj->SetStringField(TEXT("asset_path"), Schema->GetPathName());
    Obj->SetStringField(TEXT("role"), bHasRole ? RoleStr : FString());
    Obj->SetNumberField(TEXT("skeleton_index"), RemoveIndex);
    Obj->SetStringField(TEXT("removed_skeleton_path"), RemovedSkeletonPath);
    Obj->SetNumberField(TEXT("roled_skeleton_count"), NewCount);
    Obj->SetNumberField(TEXT("previous_count"), PreviousCount);
    Obj->SetBoolField(TEXT("removed"), bRemoved);
    Obj->SetBoolField(TEXT("already_absent"), false);
    mcp_common::AddSaveOutcome(Obj, bSaved, SaveError);
    return mcp_common::MakeOutcomeReply(Obj, bRemoved && bSaved,
        PoseSearch_EditError(bRemoved, TEXT("removed"), bSaved, TEXT("remove_pose_search_roled_skeleton")));
}

// ---------------------------------------------------------------------------
// Runtime motion-matching inspection (live PIE) — get_pose_search_runtime_state /
// evaluate_pose_search_query.
//
// These two probe the LIVE running world (why does a Motion Matching chooser
// return null?). They resolve a PIE/Game actor, read its skeletal-mesh
// AnimInstance and its MotionTrajectory (the FTransformTrajectory that
// UCharacterTrajectoryComponent — or any custom component — stores), and
// (for evaluate) drive UPoseSearchLibrary::MotionMatch against a loaded
// UPoseSearchDatabase, reporting the best-match asset + search cost.
//
// GOTCHA (trajectory read is generic): rather than hard-link the Experimental
// MotionTrajectory module, we find the live FTransformTrajectory by reflection —
// the first FStructProperty on any of the actor's components whose UScriptStruct
// is FTransformTrajectory::StaticStruct() (FTransformTrajectory lives in the
// Engine module, already a dependency). This matches UCharacterTrajectoryComponent
// ("Trajectory") and any project component that stores one.
//
// GOTCHA (per-channel cost): FPoseSearchBlueprintResult (the BlueprintPure
// MotionMatch output) exposes only the scalar SearchCost, not a per-channel
// breakdown (that lives in the low-level UE::PoseSearch::FPoseSearchCost /
// FSearchContext path, editor/trace-gated). So per_channel_cost is returned
// empty with a note — evaluate is best-effort as scoped.
// ---------------------------------------------------------------------------
namespace
{
    // Resolve the target world honoring an optional 'world' param.
    //   world == "editor"           -> the editor world (mcp_common::GetEditorWorld).
    //   world == "pie" / "game"     -> the live PIE/Game world; nullptr (OutMode="none")
    //                                  when no such session is running.
    //   world omitted               -> prefer the live PIE/Game world, else fall back
    //                                  to the editor world.
    // CANONICAL WORLD RESOLUTION. Pose history / trajectory are read off a LIVE character, so
    // reading the client's copy of a server-driven pawn is exactly the kind of correct-but-
    // wrong-world answer that reads as a broken feature.
    //
    //   'editor'                      -> the editor world.
    //   'pie' / 'game'                -> the live world; nullptr (OutMode="none") when none.
    //   omitted                       -> prefer the live world, else the editor world
    //                                    (that IS mcp_common::GetActiveWorld's order).
    //   'server' / 'client' / 'pie:N' -> that world; OutMode reports the resolved world's real type.
    UWorld* ResolveWorld_PoseSearch(const TSharedPtr<FJsonObject>& Params, FString& OutMode)
    {
        FString WorldParam;
        if (Params.IsValid())
        {
            Params->TryGetStringField(TEXT("world"), WorldParam);
        }
        WorldParam = WorldParam.TrimStartAndEnd();

        // Label a resolved world by what it ACTUALLY is, not by what was asked for.
        auto ModeOf = [](const UWorld* W) -> FString
        {
            if (!W) { return TEXT("none"); }
            switch (W->WorldType)
            {
            case EWorldType::PIE:    return TEXT("pie");
            case EWorldType::Game:   return TEXT("game");
            case EWorldType::Editor: return TEXT("editor");
            default:                 return FString(LexToString(W->WorldType.GetValue())).ToLower();
            }
        };

        // Omitted -> the canonical "whatever is live, else the editor" resolver.
        if (WorldParam.IsEmpty())
        {
            UWorld* Active = mcp_common::GetActiveWorld();
            OutMode = ModeOf(Active);
            return Active;
        }

        // `world` is given from here on, so the default selector passed below never applies.
        FString Selector;
        FString UnusedError;
        if (UWorld* Resolved = mcp_common::ResolveWorldSelector(Params, TEXT("editor"), Selector, UnusedError))
        {
            OutMode = ModeOf(Resolved);
            return Resolved;
        }

        // Explicit live-world request with no PIE session: also accept an EWorldType::Game
        // world (a cooked or -game process).
        if (!Selector.Equals(TEXT("editor"), ESearchCase::IgnoreCase))
        {
            if (UWorld* Active = mcp_common::ActiveGameWorld())
            {
                OutMode = TEXT("game");
                return Active;
            }
        }

        OutMode = TEXT("none");
        return nullptr;
    }

    // Resolve the actor to inspect: explicit actor_name (by name or label), else the
    // first player controller's pawn (the locally-controlled character).
    AActor* ResolveActor_PoseSearch(UWorld* World, const TSharedPtr<FJsonObject>& Params, FString& OutHow)
    {
        if (!World)
        {
            return nullptr;
        }
        FString ActorName;
        if (Params->TryGetStringField(TEXT("actor_name"), ActorName) && !ActorName.IsEmpty())
        {
            OutHow = TEXT("actor_name");
            return mcp_common::FindActorByName(World, ActorName);
        }
        OutHow = TEXT("player_pawn");
        if (APlayerController* PC = World->GetFirstPlayerController())
        {
            return PC->GetPawn();
        }
        return nullptr;
    }

    // Find the first live FTransformTrajectory on any of the actor's components by
    // reflection. Returns the struct pointer (or nullptr) and fills the source names.
    const FTransformTrajectory* FindActorTrajectory_PoseSearch(AActor* Actor, FString& OutComponentName, FString& OutPropertyName)
    {
        if (!Actor)
        {
            return nullptr;
        }
        for (UActorComponent* Comp : Actor->GetComponents())
        {
            if (!Comp)
            {
                continue;
            }
            for (TFieldIterator<FStructProperty> It(Comp->GetClass()); It; ++It)
            {
                FStructProperty* StructProp = *It;
                if (StructProp->Struct == FTransformTrajectory::StaticStruct())
                {
                    OutComponentName = Comp->GetName();
                    OutPropertyName = StructProp->GetName();
                    return StructProp->ContainerPtrToValuePtr<FTransformTrajectory>(Comp);
                }
            }
        }
        return nullptr;
    }

    // Serialize a FTransformTrajectory's samples (Position / Facing quat / TimeInSeconds).
    // MaxSamples <= 0 emits every sample.
    void SerializeTrajectory_PoseSearch(const FTransformTrajectory* Trajectory, int32 MaxSamples, TArray<TSharedPtr<FJsonValue>>& OutSamples)
    {
        if (!Trajectory)
        {
            return;
        }
        for (const FTransformTrajectorySample& S : Trajectory->Samples)
        {
            if (MaxSamples > 0 && OutSamples.Num() >= MaxSamples)
            {
                break;
            }
            TSharedPtr<FJsonObject> SampleObj = MakeShared<FJsonObject>();
            SampleObj->SetNumberField(TEXT("time_in_seconds"), S.TimeInSeconds);

            SampleObj->SetObjectField(TEXT("position"), mcp_common::VectorToJsonObject(S.Position));

            TSharedPtr<FJsonObject> FacingObj = MakeShared<FJsonObject>();
            FacingObj->SetNumberField(TEXT("x"), S.Facing.X);
            FacingObj->SetNumberField(TEXT("y"), S.Facing.Y);
            FacingObj->SetNumberField(TEXT("z"), S.Facing.Z);
            FacingObj->SetNumberField(TEXT("w"), S.Facing.W);
            SampleObj->SetObjectField(TEXT("facing"), FacingObj);

            OutSamples.Add(MakeShared<FJsonValueObject>(SampleObj));
        }
    }

    // Read-only walk of a UPoseSearchDatabase's schema + channels + anim asset count
    // into an existing JSON object (mirrors get_pose_search_database_info's shape).
    void SerializeDatabaseSummary_PoseSearch(UPoseSearchDatabase* Database, const TSharedPtr<FJsonObject>& Out)
    {
        if (!Database || !Out.IsValid())
        {
            return;
        }
        Out->SetStringField(TEXT("schema_path"),
            Database->Schema ? Database->Schema->GetPathName() : FString());
        Out->SetNumberField(TEXT("animation_asset_count"), Database->GetNumAnimationAssets());

        TArray<TSharedPtr<FJsonValue>> ChannelsJson;
        int32 SchemaCardinality = 0;
        if (Database->Schema)
        {
            SchemaCardinality = Database->Schema->SchemaCardinality;
            ChannelsJson = PoseSearch_ChannelsJson(Database->Schema);
        }
        Out->SetNumberField(TEXT("schema_cardinality"), SchemaCardinality);
        Out->SetNumberField(TEXT("channel_count"), ChannelsJson.Num());
        Out->SetArrayField(TEXT("channels"), ChannelsJson);
    }
}

// MCP:get_pose_search_runtime_state - Read-only report of the live motion-matching state on a PIE/Game actor (why a chooser returns null): its AnimInstance, its MotionTrajectory samples, whether a PoseSearchHistoryCollector node named pose_history_name exists, and (optionally) the target database's schema/channels.
//   @param world - Which world to resolve: absent (default) = prefer the live PIE/Game world, else the editor world | 'server' (the PIE world with authority -- what a server-driven character lives in) | 'client' | 'pie:N' | 'pie'/'game' force the live session (errors if none running) | 'editor' forces the editor world.
//   @param actor_name - Actor name or label to inspect. Omitted = the first player controller's pawn (the locally-controlled character).
//   @param pose_history_name - Tag of the PoseSearchHistoryCollector anim-graph node to look up on the AnimInstance (default 'PoseHistory'). A missing node is the usual reason a query builds an empty pose portion.
//   @param database_path - Optional UPoseSearchDatabase asset path; when given, its schema_path/schema_cardinality/channels/animation_asset_count are included.
//   @param max_trajectory_samples - Cap on emitted trajectory samples (<=0 = all; default 0).
//   @returns { world_mode, actor_name, actor_resolved, actor_resolved_by, skeletal_mesh_component, anim_instance_class, pose_history_name, pose_history_found, trajectory:{found,component,property,sample_count,is_trajectory_empty,samples[]}, is_trajectory_empty, database?:{database_path,schema_path,schema_cardinality,channel_count,channels[],animation_asset_count}, note, world_name, world_package, world_type, net_mode, pie_instance }
TSharedPtr<FJsonObject> HandleGetPoseSearchRuntimeState(const TSharedPtr<FJsonObject>& Params)
{
    FString WorldMode;
    UWorld* World = ResolveWorld_PoseSearch(Params, WorldMode);
    if (!World)
    {
        return mcp_common::MakeErrorReply(
            TEXT("get_pose_search_runtime_state: no live world resolved (world='pie'/'game' requested but no Play-In-Editor / game session is running)"));
    }

    FString ResolvedBy;
    AActor* Actor = ResolveActor_PoseSearch(World, Params, ResolvedBy);

    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    Data->SetStringField(TEXT("world_mode"), WorldMode);
    // Pose history/trajectory only exist on the LIVE character; reading the client's copy
    // of a server-driven pawn gives an empty-but-correct answer, so say which world was read.
    mcp_common::AddWorldEvidence(Data, World);
    Data->SetStringField(TEXT("actor_resolved_by"), ResolvedBy);

    if (!Actor)
    {
        FString ActorName;
        Params->TryGetStringField(TEXT("actor_name"), ActorName);
        Data->SetBoolField(TEXT("actor_resolved"), false);
        Data->SetStringField(TEXT("actor_name"), ActorName);
        Data->SetStringField(TEXT("note"), ActorName.IsEmpty()
            ? TEXT("No actor_name given and no player pawn found in the resolved world")
            : FString::Printf(TEXT("Actor not found: %s (world=%s)"), *ActorName, *WorldMode));
        return mcp_common::MakeOkReply(Data);
    }

    Data->SetBoolField(TEXT("actor_resolved"), true);
    Data->SetStringField(TEXT("actor_name"), Actor->GetName());

    // AnimInstance off the actor's skeletal-mesh component.
    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    UAnimInstance* AnimInstance = SkelComp ? SkelComp->GetAnimInstance() : nullptr;
    Data->SetStringField(TEXT("skeletal_mesh_component"), SkelComp ? SkelComp->GetName() : FString());
    Data->SetStringField(TEXT("anim_instance_class"),
        AnimInstance ? AnimInstance->GetClass()->GetPathName() : FString());

    // Pose-history collector node lookup (a missing node = empty pose query).
    FString PoseHistoryName = TEXT("PoseHistory");
    Params->TryGetStringField(TEXT("pose_history_name"), PoseHistoryName);
    bool bPoseHistoryFound = false;
    if (AnimInstance)
    {
        bPoseHistoryFound = UPoseSearchLibrary::FindPoseHistoryNode(FName(*PoseHistoryName), AnimInstance) != nullptr;
    }
    Data->SetStringField(TEXT("pose_history_name"), PoseHistoryName);
    Data->SetBoolField(TEXT("pose_history_found"), bPoseHistoryFound);

    // Live MotionTrajectory (read by reflection — component-type-agnostic).
    int32 MaxSamples = 0;
    Params->TryGetNumberField(TEXT("max_trajectory_samples"), MaxSamples);
    FString TrajComp, TrajProp;
    const FTransformTrajectory* Trajectory = FindActorTrajectory_PoseSearch(Actor, TrajComp, TrajProp);
    TArray<TSharedPtr<FJsonValue>> SamplesJson;
    SerializeTrajectory_PoseSearch(Trajectory, MaxSamples, SamplesJson);
    const int32 TotalSamples = Trajectory ? Trajectory->Samples.Num() : 0;
    const bool bTrajectoryEmpty = (TotalSamples == 0);

    TSharedPtr<FJsonObject> TrajObj = MakeShared<FJsonObject>();
    TrajObj->SetBoolField(TEXT("found"), Trajectory != nullptr);
    TrajObj->SetStringField(TEXT("component"), TrajComp);
    TrajObj->SetStringField(TEXT("property"), TrajProp);
    TrajObj->SetNumberField(TEXT("sample_count"), TotalSamples);
    TrajObj->SetBoolField(TEXT("is_trajectory_empty"), bTrajectoryEmpty);
    TrajObj->SetArrayField(TEXT("samples"), SamplesJson);
    Data->SetObjectField(TEXT("trajectory"), TrajObj);
    Data->SetBoolField(TEXT("is_trajectory_empty"), bTrajectoryEmpty);

    // Optional database summary.
    FString DatabasePath;
    if (Params->TryGetStringField(TEXT("database_path"), DatabasePath) && !DatabasePath.IsEmpty())
    {
        UPoseSearchDatabase* Database = LoadObject<UPoseSearchDatabase>(nullptr, *DatabasePath);
        if (Database)
        {
            TSharedPtr<FJsonObject> DbObj = MakeShared<FJsonObject>();
            DbObj->SetStringField(TEXT("database_path"), Database->GetPathName());
            SerializeDatabaseSummary_PoseSearch(Database, DbObj);
            Data->SetObjectField(TEXT("database"), DbObj);
        }
        else
        {
            Data->SetStringField(TEXT("database_note"),
                FString::Printf(TEXT("UPoseSearchDatabase not found: %s"), *DatabasePath));
        }
    }

    Data->SetStringField(TEXT("note"), (!AnimInstance)
        ? TEXT("Actor has no skeletal-mesh AnimInstance; motion matching cannot run on it.")
        : (!bPoseHistoryFound
            ? TEXT("No PoseSearchHistoryCollector node found for pose_history_name; a MotionMatch query would have no pose history to build its query from (common cause of a null chooser result).")
            : (bTrajectoryEmpty
                ? TEXT("No MotionTrajectory samples on the actor; the trajectory portion of the query is empty.")
                : TEXT("AnimInstance + pose-history node + trajectory all present."))));
    return mcp_common::MakeOkReply(Data);
}

// MCP:evaluate_pose_search_query - Run a live motion-matching query on a PIE/Game actor against a loaded UPoseSearchDatabase (UPoseSearchLibrary::MotionMatch) and return the best-match asset + search cost, plus the query trajectory. Diagnoses why a chooser returns null. Best-effort: per-channel cost is not exposed by the BlueprintPure result.
//   @param world - Which world to resolve: absent (default) = prefer the live PIE/Game world | 'server' (the PIE world with authority) | 'client' | 'pie:N' | 'pie'/'game' force the live session (errors if none running) | 'editor' forces the editor world.
//   @param actor_name - Actor name or label whose AnimInstance drives the query. Omitted = the first player controller's pawn.
//   @param database_path - UPoseSearchDatabase asset path to search (required).
//   @param pose_history_name - Tag of the PoseSearchHistoryCollector anim-graph node used to build the query (default 'PoseHistory').
//   @param max_trajectory_samples - Cap on emitted query trajectory samples (<=0 = all; default 0).
//   @returns { world_mode, actor_name, actor_resolved, anim_instance_class, pose_history_name, pose_history_found, database_path, query_trajectory_samples[], trajectory_sample_count, is_trajectory_empty, has_match, best_match_asset, best_match_database, best_cost, selected_time, is_continuing_pose_search, wanted_play_rate, is_mirrored, is_looping, per_channel_cost[], note, world_name, world_package, world_type, net_mode, pie_instance }
TSharedPtr<FJsonObject> HandleEvaluatePoseSearchQuery(const TSharedPtr<FJsonObject>& Params)
{
    FString DatabasePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("database_path"), DatabasePath)) { return Missing; }

    FString WorldMode;
    UWorld* World = ResolveWorld_PoseSearch(Params, WorldMode);
    if (!World)
    {
        return mcp_common::MakeErrorReply(
            TEXT("evaluate_pose_search_query: no live world resolved (world='pie'/'game' requested but no Play-In-Editor / game session is running)"));
    }

    UPoseSearchDatabase* Database = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadOrError(DatabasePath, TEXT("UPoseSearchDatabase"), Database)) { return Error; }

    FString ResolvedBy;
    AActor* Actor = ResolveActor_PoseSearch(World, Params, ResolvedBy);
    if (!Actor)
    {
        FString ActorName;
        Params->TryGetStringField(TEXT("actor_name"), ActorName);
        return mcp_common::MakeErrorReply(ActorName.IsEmpty()
            ? TEXT("evaluate_pose_search_query: no actor_name given and no player pawn found in the resolved world")
            : FString::Printf(TEXT("evaluate_pose_search_query: actor not found: %s"), *ActorName));
    }

    USkeletalMeshComponent* SkelComp = Actor->FindComponentByClass<USkeletalMeshComponent>();
    UAnimInstance* AnimInstance = SkelComp ? SkelComp->GetAnimInstance() : nullptr;

    FString PoseHistoryName = TEXT("PoseHistory");
    Params->TryGetStringField(TEXT("pose_history_name"), PoseHistoryName);

    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    Data->SetStringField(TEXT("world_mode"), WorldMode);
    // Which world the queried character was read from (see get_pose_search_runtime_state).
    mcp_common::AddWorldEvidence(Data, World);
    Data->SetStringField(TEXT("actor_name"), Actor->GetName());
    Data->SetBoolField(TEXT("actor_resolved"), true);
    Data->SetStringField(TEXT("database_path"), Database->GetPathName());
    Data->SetStringField(TEXT("pose_history_name"), PoseHistoryName);
    Data->SetStringField(TEXT("anim_instance_class"),
        AnimInstance ? AnimInstance->GetClass()->GetPathName() : FString());

    // Query trajectory (same reflective read as the runtime-state report).
    int32 MaxSamples = 0;
    Params->TryGetNumberField(TEXT("max_trajectory_samples"), MaxSamples);
    FString TrajComp, TrajProp;
    const FTransformTrajectory* Trajectory = FindActorTrajectory_PoseSearch(Actor, TrajComp, TrajProp);
    TArray<TSharedPtr<FJsonValue>> SamplesJson;
    SerializeTrajectory_PoseSearch(Trajectory, MaxSamples, SamplesJson);
    const int32 TotalSamples = Trajectory ? Trajectory->Samples.Num() : 0;
    Data->SetArrayField(TEXT("query_trajectory_samples"), SamplesJson);
    Data->SetNumberField(TEXT("trajectory_sample_count"), TotalSamples);
    Data->SetBoolField(TEXT("is_trajectory_empty"), TotalSamples == 0);

    // per_channel_cost is not exposed by the BlueprintPure result path (see the per-channel cost
    // GOTCHA above).
    Data->SetArrayField(TEXT("per_channel_cost"), TArray<TSharedPtr<FJsonValue>>());

    bool bPoseHistoryFound = false;
    if (!AnimInstance)
    {
        Data->SetBoolField(TEXT("pose_history_found"), false);
        Data->SetBoolField(TEXT("has_match"), false);
        Data->SetStringField(TEXT("best_match_asset"), FString());
        Data->SetNumberField(TEXT("best_cost"), MAX_flt);
        Data->SetStringField(TEXT("note"),
            TEXT("Actor has no skeletal-mesh AnimInstance; MotionMatch requires one. Cannot evaluate."));
        return mcp_common::MakeOkReply(Data);
    }

    bPoseHistoryFound = UPoseSearchLibrary::FindPoseHistoryNode(FName(*PoseHistoryName), AnimInstance) != nullptr;
    Data->SetBoolField(TEXT("pose_history_found"), bPoseHistoryFound);

    // Drive the core motion-matching algorithm. MotionMatch builds an FSearchContext
    // internally from the AnimInstance + the named pose-history collector node, runs
    // the search against the given database, and fills FPoseSearchBlueprintResult.
    // A null SelectedAnim (SearchCost == MAX_flt) is the "chooser returns null"
    // symptom — usually a missing pose-history node or an empty query.
    FPoseSearchBlueprintResult Result;
    TArray<UObject*> AssetsToSearch;
    AssetsToSearch.Add(Database);
    UPoseSearchLibrary::MotionMatch(
        AnimInstance,
        AssetsToSearch,
        FName(*PoseHistoryName),
        FPoseSearchContinuingProperties(),
        FPoseSearchFutureProperties(),
        Result);

    const bool bHasMatch = Result.SelectedAnim != nullptr;
    Data->SetBoolField(TEXT("has_match"), bHasMatch);
    Data->SetStringField(TEXT("best_match_asset"),
        Result.SelectedAnim ? Result.SelectedAnim->GetPathName() : FString());
    Data->SetStringField(TEXT("best_match_database"),
        Result.SelectedDatabase ? Result.SelectedDatabase->GetPathName() : FString());
    Data->SetNumberField(TEXT("best_cost"), Result.SearchCost);
    Data->SetNumberField(TEXT("selected_time"), Result.SelectedTime);
    Data->SetBoolField(TEXT("is_continuing_pose_search"), Result.bIsContinuingPoseSearch);
    Data->SetNumberField(TEXT("wanted_play_rate"), Result.WantedPlayRate);
    Data->SetBoolField(TEXT("is_mirrored"), Result.bIsMirrored);
    Data->SetBoolField(TEXT("is_looping"), Result.bLoop);

    Data->SetStringField(TEXT("note"), bHasMatch
        ? TEXT("MotionMatch returned a valid best-match. per_channel_cost is empty (not exposed by the BlueprintPure result; use the low-level FSearchContext/FPoseSearchCost path for a channel breakdown).")
        : (!bPoseHistoryFound
            ? TEXT("MotionMatch returned no match and no PoseSearchHistoryCollector node named pose_history_name was found -- the query has no pose history, so the chooser resolves to null. Add/rename the collector node in the anim graph.")
            : TEXT("MotionMatch returned no match though a pose-history node exists -- check that the database index is built, its schema matches the skeleton, and the query trajectory is non-empty.")));
    return mcp_common::MakeOkReply(Data);
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("add_animation_asset_to_pose_search_database"), &HandleAddAnimationAssetToPoseSearchDatabase },
    { TEXT("add_pose_search_channel_to_schema"), &HandleAddPoseSearchChannelToSchema },
    { TEXT("build_pose_search_database_index"), &HandleBuildPoseSearchDatabaseIndex },
    { TEXT("create_pose_search_database"), &HandleCreatePoseSearchDatabase },
    { TEXT("create_pose_search_schema"), &HandleCreatePoseSearchSchema },
    { TEXT("evaluate_pose_search_query"), &HandleEvaluatePoseSearchQuery },
    { TEXT("get_pose_search_runtime_state"), &HandleGetPoseSearchRuntimeState },
    { TEXT("get_pose_search_database_info"), &HandleInspectPoseSearchDatabase },
    { TEXT("get_pose_search_schema_info"), &HandleInspectPoseSearchSchema },
    { TEXT("remove_animation_asset_from_pose_search_database"), &HandleRemoveAnimationAssetFromPoseSearchDatabase },
    { TEXT("remove_pose_search_channel_from_schema"), &HandleRemovePoseSearchChannelFromSchema },
    { TEXT("remove_pose_search_roled_skeleton"), &HandleRemovePoseSearchRoledSkeleton },
    { TEXT("set_pose_search_database_schema"), &HandleSetPoseSearchDatabaseSchema },
    { TEXT("set_pose_search_schema_mirror_data_table"), &HandleSetPoseSearchSchemaMirrorDataTable },
    { TEXT("set_pose_search_schema_properties"), &HandleSetPoseSearchSchemaProperties },
    { TEXT("set_pose_search_schema_role"), &HandleSetPoseSearchSchemaRole },
    { TEXT("set_pose_search_schema_skeleton"), &HandleSetPoseSearchSchemaSkeleton },
};
} // namespace UEAgentPoseSearchCommands
