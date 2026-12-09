// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"
#include "Commands/Animation/AnimAssetUtils.h"

#include "Editor.h"
#include "EditorAssetLibrary.h"

#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "Misc/PackageName.h"

#include "Animation/Skeleton.h"                 // Engine: USkeleton, FVirtualBone, FAnimSlotGroup
#include "Animation/BlendProfile.h"             // Engine: UBlendProfile (SetBoneBlendScale)
#include "Engine/SkeletalMeshSocket.h"          // Engine: USkeletalMeshSocket
#include "ReferenceSkeleton.h"                  // Engine: FReferenceSkeleton (GetNum / GetBoneName) + FReferenceSkeletonModifier

/**
 * Skeleton editing commands.
 *
 * They are meant to run on a /Game duplicate of an engine skeleton made by create_editable_skeleton
 * (UEditorAssetLibrary::DuplicateAsset; default source /Engine/EngineMeshes/SkeletalCube_Skeleton), so engine
 * content is never mutated in place. Every command is headless-safe and goes through the engine's own API:
 *   - virtual bones, slot groups, curve names and blend profiles: USkeleton's own API, plus
 *     UBlendProfile::SetBoneBlendScale for per-bone blend scales;
 *   - sockets: NewObject<USkeletalMeshSocket>(Skeleton) + Skeleton->Sockets, the editor's own path;
 *   - the bone tree: FReferenceSkeletonModifier (Add, Remove, Rename, UpdateRefPoseTransform, SetParent), the
 *     path USkeleton itself uses; its destructor rebuilds the reference skeleton and broadcasts the change
 *     without traversing assets;
 *
 * Each mutation calls Modify() and MarkPackageDirty, then saves the package.
 */
namespace UEAgentSkeletonCommands
{

// MCP-DOMAIN: Animation

namespace
{
    const TCHAR* kDefaultSourceSkeleton = TEXT("/Engine/EngineMeshes/SkeletalCube_Skeleton");

    /** A reply payload that starts with the skeleton's asset_path. */
    TSharedPtr<FJsonObject> Skeleton_NewPayload(const USkeleton* Skeleton)
    {
        TSharedPtr<FJsonObject> Resp = MakeShared<FJsonObject>();
        Resp->SetStringField(TEXT("asset_path"), Skeleton->GetPathName());
        return Resp;
    }

    /** The payload of a removal: the entry named under NameField, removed (read back) and already_absent (the
     *  entry was not there to begin with). */
    TSharedPtr<FJsonObject> Skeleton_RemovalPayload(const USkeleton* Skeleton, const TCHAR* NameField, const FString& Name,
        bool bRemoved, bool bAlreadyAbsent)
    {
        TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
        Resp->SetStringField(NameField, Name);
        Resp->SetBoolField(TEXT("removed"), bRemoved);
        Resp->SetBoolField(TEXT("already_absent"), bAlreadyAbsent);
        return Resp;
    }

    /** Marks the skeleton's package dirty and saves it; false, with OutError, when the save fails. */
    bool Skeleton_MarkDirtyAndSave(USkeleton* Skeleton, FString& OutError)
    {
        Skeleton->MarkPackageDirty();
        return mcp_common::SaveAssetPackage(Skeleton->GetOutermost(), Skeleton, OutError);
    }

    /**
     * The reply of an edit checked by reading the skeleton back: Resp[Measured] = bApplied, the skeleton is saved,
     * and success needs both. The save runs even when the read-back disagrees, so the payload reports the state
     * the asset was left in.
     */
    TSharedPtr<FJsonObject> Skeleton_SaveCheckedReply(USkeleton* Skeleton, const TSharedPtr<FJsonObject>& Resp,
        bool bApplied, const TCHAR* Command, const TCHAR* Measured)
    {
        Resp->SetBoolField(Measured, bApplied);
        FString SaveErr;
        const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);
        if (!bApplied)
        {
            mcp_common::AddSaveOutcome(Resp, bSaved, SaveErr);
            return mcp_common::MakeOutcomeReply(Resp, false, mcp_common::MeasuredOutcomeError(Command, Measured));
        }
        return mcp_common::MakeSavedReply(Resp, bSaved, Command, SaveErr);
    }
}

// ---------------------------------------------------------------------------
// create_editable_skeleton
// ---------------------------------------------------------------------------
// MCP:create_editable_skeleton - Create a USkeleton at package_path/name by duplicating an existing skeleton (default /Engine/EngineMeshes/SkeletalCube_Skeleton), then save it, so add_bone, set_bone_transform, add_virtual_bone and the other bone tools edit a project copy instead of engine content. Idempotent by path: a skeleton already there is returned untouched with created=false and saved=false. A package_path that does not start with a slash, a source that does not exist or is not a skeleton, or another kind of asset at the target is an error, and nothing is created. A failed save, as during PIE, makes success false with save_error and keeps the new skeleton in memory. A mesh to go with it: duplicate_asset on a skeletal mesh (destination_path); inspect the result: get_skeleton_info (load_full_data=true).
//   @param package_path - UE content folder starting with a slash, e.g. /Game/MyGame
//   @param name - Asset name for the new skeleton, e.g. "SK_Creature_Skeleton"; with package_path it gives the asset path.
//   @param source_skeleton - Asset path of the skeleton to duplicate, e.g. "/Engine/EngineMeshes/SkeletalCube_Skeleton", which is also the default.
//   @returns { asset_path: string, name: string, source: string, bone_count: int, created: bool, saved: bool, save_error?: string }
TSharedPtr<FJsonObject> HandleCreateEditableSkeleton(const TSharedPtr<FJsonObject>& Params)
{
    FString PackagePath, Name;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("package_path"), PackagePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("name"), Name, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LongPackagePathError(PackagePath)) { return Error; }

    FString SourceSkeleton = kDefaultSourceSkeleton;
    Params->TryGetStringField(TEXT("source_skeleton"), SourceSkeleton);

    FString Folder, FullPath;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::JoinAssetPath(PackagePath, Name, Folder, FullPath)) { return Error; }

    // Idempotent: if it already exists, load it and return a stable payload
    // (same shape as a fresh create, created=false).
    auto BuildPayload = [&](USkeleton* Skeleton, bool bCreated) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Payload = Skeleton_NewPayload(Skeleton);
        Payload->SetStringField(TEXT("name"), Name);
        Payload->SetStringField(TEXT("source"), SourceSkeleton);
        Payload->SetNumberField(TEXT("bone_count"), Skeleton->GetReferenceSkeleton().GetNum());
        Payload->SetBoolField(TEXT("created"), bCreated);
        return Payload;
    };

    if (UEditorAssetLibrary::DoesAssetExist(FullPath))
    {
        USkeleton* Existing = mcp_common::LoadAssetOrSoftPath<USkeleton>(FullPath);
        if (!Existing)
            return mcp_common::MakeErrorReply(FString::Printf(
                TEXT("an asset that does not load as a USkeleton already exists at %s; nothing was created"), *FullPath));
        TSharedPtr<FJsonObject> Resp = BuildPayload(Existing, false);
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeNoChangeReply(Resp, TEXT("UEditorAssetLibrary::DoesAssetExist, then a USkeleton loaded from the path"));
    }

    if (!UEditorAssetLibrary::DoesAssetExist(SourceSkeleton))
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Source skeleton does not exist: %s"), *SourceSkeleton));

    // The source must be a skeleton BEFORE it is duplicated: DuplicateAsset copies any asset, and a copy of
    // another kind would be left behind at the target.
    const UObject* SourceAsset = UEditorAssetLibrary::LoadAsset(SourceSkeleton);
    if (!SourceAsset)
        return mcp_common::MakeErrorReply(FString::Printf(
            TEXT("source_skeleton %s does not load; nothing was created"), *SourceSkeleton));
    if (!SourceAsset->IsA<USkeleton>())
        return mcp_common::MakeErrorReply(FString::Printf(
            TEXT("source_skeleton %s is a %s, not a USkeleton; nothing was created"),
            *SourceSkeleton, *SourceAsset->GetClass()->GetName()));

    UObject* Duplicated = UEditorAssetLibrary::DuplicateAsset(SourceSkeleton, FullPath);
    USkeleton* NewSkeleton = Cast<USkeleton>(Duplicated);
    if (!NewSkeleton)
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("DuplicateAsset failed for %s -> %s"), *SourceSkeleton, *FullPath));

    FString SaveErr;
    const bool bSaved = mcp_common::SaveAssetPackage(NewSkeleton->GetOutermost(), NewSkeleton, SaveErr);

    TSharedPtr<FJsonObject> Resp = BuildPayload(NewSkeleton, true);
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("create_editable_skeleton"), SaveErr);
}

// ---------------------------------------------------------------------------
// add_virtual_bone
// ---------------------------------------------------------------------------
// MCP:add_virtual_bone - Add a virtual bone from source_bone to target_bone to a USkeleton asset loaded by asset path, then save the skeleton; the engine names it "VB <source>_<target>", returned as virtual_bone_name. An omitted source_bone is the first bone of the reference skeleton (usually the root) and an omitted target_bone the first other bone. Bone names are not checked against the skeleton, so a misspelt one is stored as given; the same bone for both, or a skeleton with fewer than 2 bones, is an error. Idempotent: a virtual bone that already joins that exact pair is returned with already_exists=true and saved=false, nothing written. A failed save (PIE running, read-only file) makes success false with save_error, the bone kept in memory. Inverse: remove_virtual_bone; list them: get_skeleton_info (load_full_data=true); a project copy to edit: create_editable_skeleton.
//   @param skeleton_path - USkeleton asset path, e.g. "/Game/Characters/SK_Hero_Skeleton".
//   @param source_bone - Bone the virtual bone starts from (default the first bone, usually the root); not validated.
//   @param target_bone - Bone the virtual bone points to (default the first bone that differs from source_bone); not validated.
//   @returns { asset_path: string, virtual_bone_name: string, source_bone: string, target_bone: string, virtual_bone_count: int, saved: bool, already_exists: bool }
TSharedPtr<FJsonObject> HandleAddVirtualBone(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();
    const int32 NumBones = RefSkel.GetNum();
    if (NumBones < 2)
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Skeleton has %d bones; need at least 2 for a virtual bone"), NumBones));

    // Source/target: use the caller's bones, otherwise auto-pick the first two
    // distinct real bones from the reference skeleton.
    FString SourceStr, TargetStr;
    FName SourceBone, TargetBone;
    if (Params->TryGetStringField(TEXT("source_bone"), SourceStr) && !SourceStr.IsEmpty())
    {
        SourceBone = FName(*SourceStr);
    }
    else
    {
        SourceBone = RefSkel.GetBoneName(0);
    }
    if (Params->TryGetStringField(TEXT("target_bone"), TargetStr) && !TargetStr.IsEmpty())
    {
        TargetBone = FName(*TargetStr);
    }
    else
    {
        // Pick the first bone whose name differs from the source.
        TargetBone = RefSkel.GetBoneName(1);
        for (int32 i = 0; i < NumBones; ++i)
        {
            const FName Candidate = RefSkel.GetBoneName(i);
            if (Candidate != SourceBone)
            {
                TargetBone = Candidate;
                break;
            }
        }
    }

    if (SourceBone == TargetBone)
        return mcp_common::MakeErrorReply(
            TEXT("source_bone and target_bone must be different"));

    // Both outcomes report the virtual bone between SourceBone and TargetBone.
    auto BuildPayload = [&](FName VirtualBoneName) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Payload = Skeleton_NewPayload(Skeleton);
        Payload->SetStringField(TEXT("virtual_bone_name"), VirtualBoneName.ToString());
        Payload->SetStringField(TEXT("source_bone"), SourceBone.ToString());
        Payload->SetStringField(TEXT("target_bone"), TargetBone.ToString());
        Payload->SetNumberField(TEXT("virtual_bone_count"), Skeleton->GetVirtualBones().Num());
        return Payload;
    };

    // Idempotent: check if virtual bone already exists between these bones.
    for (const FVirtualBone& VB : Skeleton->GetVirtualBones())
    {
        if (VB.SourceBoneName == SourceBone && VB.TargetBoneName == TargetBone)
        {
            // Virtual bone already exists — return success (idempotent)
            TSharedPtr<FJsonObject> Resp = BuildPayload(VB.VirtualBoneName);
            Resp->SetBoolField(TEXT("saved"), false);
            Resp->SetBoolField(TEXT("already_exists"), true);
            return mcp_common::MakeNoChangeReply(Resp, TEXT("USkeleton::GetVirtualBones holds a bone joining source_bone to target_bone"));
        }
    }

    Skeleton->Modify();

    FName OutName;
    const bool bAdded = Skeleton->AddNewVirtualBone(SourceBone, TargetBone, OutName);
    if (!bAdded)
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("AddNewVirtualBone failed for %s -> %s (already exists?)"),
                *SourceBone.ToString(), *TargetBone.ToString()));

    FString SaveErr;
    const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);
    return mcp_common::MakeSavedReply(BuildPayload(OutName), bSaved, TEXT("add_virtual_bone"), SaveErr);
}

// ---------------------------------------------------------------------------
// add_anim_slot_group
// ---------------------------------------------------------------------------
// MCP:add_anim_slot_group - Add an animation slot group (a named group that montage slots belong to; one slot per group plays at a time) to a USkeleton asset in one undo step and save the skeleton. Use it before giving a montage a slot in a new group; the montage side is create_anim_montage (slot_name) or add_montage_slot, and the inverse is remove_anim_slot_group. get_skeleton_info with load_full_data=true reports slot_group_count. Idempotent: a group that already exists returns added=false and is not changed, but the skeleton is still marked dirty and saved. A skeleton that does not load is an error. A failed save (always while PIE runs) makes success false, with saved=false and save_error. Edit a project copy (create_editable_skeleton), not engine content.
//   @param skeleton_path - USkeleton asset as a package or object path, e.g. "/Game/Characters/SK_Hero_Skeleton", as get_skeleton_info returns it.
//   @param group_name - Name of the slot group to add, compared as an FName (case ignored), e.g. "WeaponGroup".
//   @returns { asset_path: string, group_name: string, added: bool, slot_group_count: int, saved: bool, save_error?: string }
TSharedPtr<FJsonObject> HandleAddAnimSlotGroup(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, GroupName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("group_name"), GroupName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    Skeleton->Modify();

    const FName Group(*GroupName);
    // Returns true if added, false if it already existed (idempotent re-run).
    const bool bAdded = Skeleton->AddSlotGroupName(Group);

    FString SaveErr;
    const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);

    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetStringField(TEXT("group_name"), GroupName);
    Resp->SetBoolField(TEXT("added"), bAdded);
    Resp->SetNumberField(TEXT("slot_group_count"), Skeleton->GetSlotGroups().Num());
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("add_anim_slot_group"), SaveErr);
}

// ---------------------------------------------------------------------------
// add_skeleton_socket
// ---------------------------------------------------------------------------
// MCP:add_skeleton_socket - Add a socket to a USkeleton asset on a bone (the root by default) at a bone-relative location and rotation, then save; an existing socket of that name is updated in place (already_existed true). A failed save makes success false, with saved=false and save_error. A socket on a skeletal mesh asset (copied to its skeleton when that skeleton is project content): add_skeletal_mesh_socket.
//   @param skeleton_path - USkeleton asset path, e.g. "/Game/Characters/SK_Hero_Skeleton".
//   @param socket_name - Name of the socket; an existing socket with this name is updated instead of duplicated.
//   @param bone_name - Bone to attach the socket to; must exist in the skeleton (default the root bone).
//   @param location - Socket location relative to its bone as [x, y, z] (default 0,0,0)
//   @param rotation - Socket rotation relative to its bone as [pitch, yaw, roll] (default 0,0,0)
//   @returns { asset_path: string, socket_name: string, bone_name: string, socket_count: int, added: bool, already_existed: bool, saved: bool, save_error: string? }
TSharedPtr<FJsonObject> HandleAddSkeletonSocket(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, SocketName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("socket_name"), SocketName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();
    const int32 NumBones = RefSkel.GetNum();
    if (NumBones < 1)
        return mcp_common::MakeErrorReply(TEXT("Skeleton has no bones to attach a socket to"));

    // Bone: use the caller's bone (validated against the ref skeleton),
    // otherwise default to the root bone.
    FString BoneStr;
    FName BoneName;
    if (Params->TryGetStringField(TEXT("bone_name"), BoneStr) && !BoneStr.IsEmpty())
    {
        BoneName = FName(*BoneStr);
        if (RefSkel.FindBoneIndex(BoneName) == INDEX_NONE)
            return mcp_common::MakeErrorReply(
                FString::Printf(TEXT("Bone '%s' not found in skeleton"), *BoneStr));
    }
    else
    {
        BoneName = RefSkel.GetBoneName(0);
    }

    // Optional socket transform relative to its bone (default identity).
    const FVector RelLocation = mcp_common::ReadJsonVector(Params, TEXT("location"));
    const FRotator RelRotation = mcp_common::ReadJsonRotator(Params, TEXT("rotation"));

    // Both outcomes report the socket, the save result and, when the save failed, its error.
    auto BuildPayload = [&](const USkeletalMeshSocket* Socket, bool bAdded, bool bSaved, const FString& SaveErr) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
        Resp->SetStringField(TEXT("socket_name"), Socket->SocketName.ToString());
        Resp->SetStringField(TEXT("bone_name"), Socket->BoneName.ToString());
        Resp->SetNumberField(TEXT("socket_count"), Skeleton->Sockets.Num());
        Resp->SetBoolField(TEXT("added"), bAdded);
        Resp->SetBoolField(TEXT("already_existed"), !bAdded);
        mcp_common::AddSaveOutcome(Resp, bSaved, SaveErr);
        return Resp;
    };

    const FName SocketFName(*SocketName);
    // Idempotent: if a socket with this name already exists, update its bone and
    // transform in place and return its data.
    if (USkeletalMeshSocket* Existing = Skeleton->FindSocket(SocketFName))
    {
        Skeleton->Modify();
        Existing->BoneName = BoneName;
        Existing->RelativeLocation = RelLocation;
        Existing->RelativeRotation = RelRotation;

        FString SaveErr;
        const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);
        return mcp_common::MakeSavedReply(BuildPayload(Existing, /*bAdded=*/false, bSaved, SaveErr), bSaved,
            TEXT("add_skeleton_socket"), SaveErr);
    }

    Skeleton->Modify();

    // Mirrors FEditableSkeleton::HandleAddSocket: NewObject outered to the
    // skeleton, set SocketName/BoneName, then push into Skeleton->Sockets.
    USkeletalMeshSocket* NewSocket = NewObject<USkeletalMeshSocket>(Skeleton);
    if (!NewSocket)
        return mcp_common::MakeErrorReply(TEXT("Failed to create USkeletalMeshSocket"));

    NewSocket->SocketName = SocketFName;
    NewSocket->BoneName = BoneName;
    NewSocket->RelativeLocation = RelLocation;
    NewSocket->RelativeRotation = RelRotation;
    Skeleton->Sockets.Add(NewSocket);

    FString SaveErr;
    const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);
    return mcp_common::MakeSavedReply(BuildPayload(NewSocket, /*bAdded=*/true, bSaved, SaveErr), bSaved,
        TEXT("add_skeleton_socket"), SaveErr);
}

// ---------------------------------------------------------------------------
// remove_virtual_bone
// ---------------------------------------------------------------------------
// MCP:remove_virtual_bone - Remove a virtual bone from a USkeleton asset, named directly or found by its source and target bones, then save. Idempotent: no match returns removed false and already_absent true without saving. Returns the remaining virtual_bone_names; removed is read back from them, and a virtual bone still there or a failed save returns success false.
//   @param skeleton_path - USkeleton asset path, e.g. "/Game/Characters/SK_Hero_Skeleton".
//   @param virtual_bone_name - Full virtual bone name with its "VB " prefix, e.g. "VB pelvis_hand_r"; when given, source_bone and target_bone are ignored.
//   @param source_bone - Source bone name; used with target_bone to resolve the virtual bone when virtual_bone_name is omitted.
//   @param target_bone - Target bone name; used with source_bone to resolve the virtual bone when virtual_bone_name is omitted.
//   @returns { asset_path: string, virtual_bone_name: string, removed: bool, already_absent: bool, virtual_bone_count: int, virtual_bone_names: [string], saved: bool }
TSharedPtr<FJsonObject> HandleRemoveVirtualBone(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    // Resolve the target virtual bone name. Accept the VB-prefixed name directly,
    // or resolve from source_bone/target_bone the same way add_virtual_bone does.
    FName TargetName;
    FString VBName;
    if (Params->TryGetStringField(TEXT("virtual_bone_name"), VBName) && !VBName.IsEmpty())
    {
        TargetName = FName(*VBName);
    }
    else
    {
        FString SourceStr, TargetStr;
        const bool bHasSource = Params->TryGetStringField(TEXT("source_bone"), SourceStr) && !SourceStr.IsEmpty();
        const bool bHasTarget = Params->TryGetStringField(TEXT("target_bone"), TargetStr) && !TargetStr.IsEmpty();
        if (!bHasSource || !bHasTarget)
            return mcp_common::MakeErrorReply(
                TEXT("Provide virtual_bone_name, or both source_bone and target_bone"));

        const FName SourceBone(*SourceStr);
        const FName TargetBone(*TargetStr);
        for (const FVirtualBone& VB : Skeleton->GetVirtualBones())
        {
            if (VB.SourceBoneName == SourceBone && VB.TargetBoneName == TargetBone)
            {
                TargetName = VB.VirtualBoneName;
                break;
            }
        }
    }

    // Scan for an existing virtual bone matching the resolved name.
    bool bFound = false;
    if (!TargetName.IsNone())
    {
        for (const FVirtualBone& VB : Skeleton->GetVirtualBones())
        {
            if (VB.VirtualBoneName == TargetName)
            {
                bFound = true;
                break;
            }
        }
    }

    // Both outcomes report the virtual bone and the virtual bones the skeleton has left.
    auto BuildPayload = [&](bool bRemoved, bool bAlreadyAbsent) -> TSharedPtr<FJsonObject>
    {
        TArray<TSharedPtr<FJsonValue>> Names;
        for (const FVirtualBone& VB : Skeleton->GetVirtualBones())
        {
            Names.Add(MakeShared<FJsonValueString>(VB.VirtualBoneName.ToString()));
        }
        TSharedPtr<FJsonObject> Resp = Skeleton_RemovalPayload(Skeleton, TEXT("virtual_bone_name"),
            TargetName.IsNone() ? VBName : TargetName.ToString(), bRemoved, bAlreadyAbsent);
        Resp->SetNumberField(TEXT("virtual_bone_count"), Skeleton->GetVirtualBones().Num());
        Resp->SetArrayField(TEXT("virtual_bone_names"), Names);
        return Resp;
    };

    if (!bFound)
    {
        // Idempotent: nothing to remove.
        TSharedPtr<FJsonObject> Resp = BuildPayload(/*bRemoved=*/false, /*bAlreadyAbsent=*/true);
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOkReply(Resp);
    }

    Skeleton->Modify();
    // USkeleton::RemoveVirtualBones(const TArray<FName>&) is ENGINE_API and self-guards.
    Skeleton->RemoveVirtualBones({ TargetName });

    // Read back: no virtual bone of that name is left on the skeleton.
    const bool bRemoved = !Skeleton->GetVirtualBones().ContainsByPredicate(
        [&TargetName](const FVirtualBone& VB) { return VB.VirtualBoneName == TargetName; });
    TSharedPtr<FJsonObject> Resp = BuildPayload(bRemoved, /*bAlreadyAbsent=*/false);
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bRemoved, TEXT("remove_virtual_bone"), TEXT("removed"));
}

// ---------------------------------------------------------------------------
// remove_anim_slot_group
// ---------------------------------------------------------------------------
// MCP:remove_anim_slot_group - Remove an animation slot group from a skeleton (idempotent; guarded against missing group) and save it. removed is read back; a group still found or a failed save makes success false.
//   @param skeleton_path - Path to the USkeleton asset.
//   @param group_name - Name of the slot group to remove.
//   @returns { asset_path: string, group_name: string, removed: bool, already_absent: bool, slot_group_count: int, slot_group_names: [string], saved: bool }
TSharedPtr<FJsonObject> HandleRemoveAnimSlotGroup(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, GroupName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("group_name"), GroupName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    // Both outcomes report the group and the slot groups the skeleton has left.
    auto BuildPayload = [&](bool bRemoved, bool bAlreadyAbsent) -> TSharedPtr<FJsonObject>
    {
        TArray<TSharedPtr<FJsonValue>> Names;
        for (const FAnimSlotGroup& Grp : Skeleton->GetSlotGroups())
        {
            Names.Add(MakeShared<FJsonValueString>(Grp.GroupName.ToString()));
        }
        TSharedPtr<FJsonObject> Resp = Skeleton_RemovalPayload(Skeleton, TEXT("group_name"), GroupName, bRemoved, bAlreadyAbsent);
        Resp->SetNumberField(TEXT("slot_group_count"), Skeleton->GetSlotGroups().Num());
        Resp->SetArrayField(TEXT("slot_group_names"), Names);
        return Resp;
    };

    const FName Group(*GroupName);

    // CRITICAL crash guard: USkeleton::RemoveSlotGroup derefs null if the group is
    // absent. FindAnimSlotGroup returns nullptr when absent -> must NOT call Remove.
    if (Skeleton->FindAnimSlotGroup(Group) == nullptr)
    {
        TSharedPtr<FJsonObject> Resp = BuildPayload(/*bRemoved=*/false, /*bAlreadyAbsent=*/true);
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOkReply(Resp);
    }

    Skeleton->Modify();
    Skeleton->RemoveSlotGroup(Group);

    // Read back: the skeleton no longer finds the group.
    const bool bRemoved = Skeleton->FindAnimSlotGroup(Group) == nullptr;
    TSharedPtr<FJsonObject> Resp = BuildPayload(bRemoved, /*bAlreadyAbsent=*/false);
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bRemoved, TEXT("remove_anim_slot_group"), TEXT("removed"));
}

// ---------------------------------------------------------------------------
// remove_skeleton_socket
// ---------------------------------------------------------------------------
// MCP:remove_skeleton_socket - Remove a socket from the socket list of a USkeleton asset and save it. Idempotent: a missing socket returns removed false and already_absent true without saving. removed is read back; a socket still listed or a failed save makes success false. Returns socket_count and the remaining socket_names; sockets that exist only on a skeletal mesh are untouched (use remove_skeletal_mesh_socket).
//   @param skeleton_path - USkeleton asset path, e.g. "/Game/Characters/SK_Hero_Skeleton".
//   @param socket_name - Name of the socket to remove (case-insensitive).
//   @returns { asset_path: string, socket_name: string, removed: bool, already_absent: bool, socket_count: int, socket_names: [string], saved: bool }
TSharedPtr<FJsonObject> HandleRemoveSkeletonSocket(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, SocketName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("socket_name"), SocketName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    // Both outcomes report the socket and the sockets the skeleton has left.
    auto BuildPayload = [&](bool bRemoved, bool bAlreadyAbsent) -> TSharedPtr<FJsonObject>
    {
        TArray<TSharedPtr<FJsonValue>> Names;
        for (const USkeletalMeshSocket* Sock : Skeleton->Sockets)
        {
            if (Sock)
            {
                Names.Add(MakeShared<FJsonValueString>(Sock->SocketName.ToString()));
            }
        }
        TSharedPtr<FJsonObject> Resp = Skeleton_RemovalPayload(Skeleton, TEXT("socket_name"), SocketName, bRemoved, bAlreadyAbsent);
        Resp->SetNumberField(TEXT("socket_count"), Skeleton->Sockets.Num());
        Resp->SetArrayField(TEXT("socket_names"), Names);
        return Resp;
    };

    int32 Idx = INDEX_NONE;
    USkeletalMeshSocket* Socket = Skeleton->FindSocketAndIndex(FName(*SocketName), Idx);

    if (!Socket || Idx == INDEX_NONE)
    {
        // Idempotent: nothing to remove.
        TSharedPtr<FJsonObject> Resp = BuildPayload(/*bRemoved=*/false, /*bAlreadyAbsent=*/true);
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOkReply(Resp);
    }

    Skeleton->Modify();
    Skeleton->Sockets.RemoveAt(Idx);

    // Read back: the socket object is off the skeleton's socket list.
    const bool bRemoved = !Skeleton->Sockets.Contains(Socket);
    TSharedPtr<FJsonObject> Resp = BuildPayload(bRemoved, /*bAlreadyAbsent=*/false);
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bRemoved, TEXT("remove_skeleton_socket"), TEXT("removed"));
}

// ===========================================================================
// Bone tree CRUD via FReferenceSkeletonModifier.
//
// ReferenceSkeleton.h (FReferenceSkeletonModifier) is the engine's own
// public API for USkeleton bone tree mutation. Its destructor triggers
// RefSkeleton.RebuildRefSkeleton (ReferenceSkeleton.cpp) which only calls
// HandleReferenceSkeletonChange (Skeleton.cpp) — a delegate broadcast,
// no asset traversal, no SkeletalMesh::Build, no PIE required. Headless-safe.
//
// The modifier requires friend access to USkeleton::ReferenceSkeleton
// (Skeleton.h) which is granted for it.
// ===========================================================================

namespace
{
    /** Read a {location:[x,y,z], rotation:[p,y,r], scale:[x,y,z]} JSON object into FTransform.
     *  Tolerates missing fields (defaults to identity). Returns true on success.
     */
    bool ParseBoneTransformJson(const TSharedPtr<FJsonObject>& Json, FTransform& Out)
    {
        Out = FTransform::Identity;
        if (!Json.IsValid())
        {
            return true;
        }
        const FVector Loc = mcp_common::ReadJsonVector(Json, TEXT("location"));
        const FRotator Rot = mcp_common::ReadJsonRotator(Json, TEXT("rotation"));
        const FVector Scl = mcp_common::ReadJsonVector(Json, TEXT("scale"));
        // Treat scale 0,0,0 as a request for identity scale (helps when caller
        // forgets to provide scale at all — UE's default is 1,1,1 not 0,0,0).
        Out.SetLocation(Loc);
        Out.SetRotation(Rot.Quaternion());
        if (Scl.IsNearlyZero())
        {
            Out.SetScale3D(FVector::OneVector);
        }
        else
        {
            Out.SetScale3D(Scl);
        }
        return true;
    }

    /** Build the standard response payload for bone mutation commands. */
    TSharedPtr<FJsonObject> MakeBoneResponse(
        USkeleton* Skeleton,
        FReferenceSkeletonModifier& Mod,
        const FName& BoneName,
        int32 BoneIndex,
        int32 ParentIndex,
        const TCHAR* Op)
    {
        TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
        Resp->SetStringField(TEXT("bone_name"), BoneName.ToString());
        Resp->SetNumberField(TEXT("bone_index"), BoneIndex);
        Resp->SetNumberField(TEXT("parent_index"), ParentIndex);
        Resp->SetNumberField(TEXT("bone_count"), Mod.GetReferenceSkeleton().GetNum());
        Resp->SetStringField(TEXT("op"), Op);
        return Resp;
    }
}

// ---------------------------------------------------------------------------
// add_bone
// ---------------------------------------------------------------------------
// MCP:add_bone - Add a bone named bone_name to the reference skeleton of a USkeleton asset under parent_name (omitted or empty: an extra root bone), with local_transform relative to the parent (a zero or missing scale becomes 1), then save the skeleton. Idempotent by name: an existing bone is returned (added false, already_existed true) without checking its parent or saving. An unknown parent is an error. added is read back (the bone is found under that parent); false, or a failed save (saved false, save_error), makes success false. Only the skeleton changes: skeletal meshes using it get no new bone, and there is no undo entry. No commit_bone_changes is needed; set_bone_parent and set_bone_transform edit bones, add_virtual_bone adds virtual ones.
//   @param skeleton_path - Path to the USkeleton asset
//   @param bone_name - Name for the new bone; when a bone of that name already exists nothing changes (added false)
//   @param parent_name - Parent bone name, or empty/null for a new root bone
//   @param local_transform - Optional {location:[x,y,z], rotation:[p,y,r], scale:[x,y,z]}, defaults to identity
//   @returns { asset_path, bone_name, bone_index, parent_index, bone_count, added, already_existed, saved, save_error?, op: "add_bone" }
TSharedPtr<FJsonObject> HandleAddBone(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, BoneName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bone_name"), BoneName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    FString ParentNameStr;
    Params->TryGetStringField(TEXT("parent_name"), ParentNameStr);
    const FName BoneFName(*BoneName);
    const FName ParentFName(ParentNameStr.IsEmpty() ? TEXT("") : *ParentNameStr);

    FTransform LocalTransform;
    const TSharedPtr<FJsonObject>* LocalXformObj = nullptr;
    if (Params->TryGetObjectField(TEXT("local_transform"), LocalXformObj) && LocalXformObj && LocalXformObj->IsValid())
    {
        ParseBoneTransformJson(*LocalXformObj, LocalTransform);
    }

    {
        // Pre-check for idempotency BEFORE calling Modify() — avoids spurious
        // dirty-flag/transaction noise on re-runs.
        FReferenceSkeletonModifier Mod(Skeleton);
        if (Mod.FindBoneIndex(BoneFName) != INDEX_NONE)
        {
            const int32 ExistingIdx = Mod.FindBoneIndex(BoneFName);
            TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
            Resp->SetStringField(TEXT("bone_name"), BoneName);
            Resp->SetNumberField(TEXT("bone_index"), ExistingIdx);
            Resp->SetNumberField(TEXT("bone_count"), Mod.GetReferenceSkeleton().GetNum());
            Resp->SetBoolField(TEXT("added"), false);
            Resp->SetBoolField(TEXT("already_existed"), true);
            Resp->SetStringField(TEXT("op"), TEXT("add_bone"));
            return mcp_common::MakeOkReply(Resp);
        }

        const int32 ParentIdx = ParentNameStr.IsEmpty() ? INDEX_NONE : Mod.FindBoneIndex(ParentFName);
        if (!ParentNameStr.IsEmpty() && ParentIdx == INDEX_NONE)
        {
            return mcp_common::MakeErrorReply(
                FString::Printf(TEXT("Parent bone '%s' not found in skeleton"), *ParentNameStr));
        }

        Skeleton->Modify();

        // bAllowMultipleRoots=true when caller explicitly wants a root bone
        // (no parent). Skeletons have bOnlyOneRootAllowed=true by default, so
        // we must opt in for the root-bone case.
        const FMeshBoneInfo Info(BoneFName, BoneName, ParentIdx);
        Mod.Add(Info, LocalTransform, /*bAllowMultipleRoots=*/ParentNameStr.IsEmpty());
        // dtor -> RebuildRefSkeleton + HandleReferenceSkeletonChange broadcast.
    }

    TSharedPtr<FJsonObject> Resp;
    bool bAdded = false;
    {
        // Re-open modifier to report the post-add state cleanly; it closes before the save.
        FReferenceSkeletonModifier Mod2(Skeleton);
        const int32 AddedIdx = Mod2.FindBoneIndex(BoneFName);
        const int32 PostParentIdx = (AddedIdx != INDEX_NONE)
            ? Mod2.GetRefBoneInfo()[AddedIdx].ParentIndex
            : INDEX_NONE;
        // Read back: the bone is in the reference skeleton, under the parent asked for (none for a root).
        bAdded = AddedIdx != INDEX_NONE && (PostParentIdx == INDEX_NONE
            ? ParentNameStr.IsEmpty()
            : Mod2.GetRefBoneInfo()[PostParentIdx].Name == ParentFName);
        Resp = MakeBoneResponse(Skeleton, Mod2, BoneFName, AddedIdx, PostParentIdx, TEXT("add_bone"));
    }
    Resp->SetBoolField(TEXT("already_existed"), false);
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bAdded, TEXT("add_bone"), TEXT("added"));
}

// ---------------------------------------------------------------------------
// remove_bone
// ---------------------------------------------------------------------------
// MCP:remove_bone - Remove a bone from the reference skeleton of a USkeleton asset through FReferenceSkeletonModifier, then save the skeleton; no commit_bone_changes is needed afterwards. Without remove_children its child bones are kept and re-parented to the removed bone's parent; with it the whole branch goes. Only the skeleton changes: skeletal meshes, animations and sockets that use the bone are not updated. Inverse: add_bone; to move a bone instead use set_bone_parent; for virtual bones use remove_virtual_bone. Idempotent: a bone that is not there changes and saves nothing and returns removed false and already_absent true. The only root bone of the skeleton (which the engine will not remove) and a virtual bone are refused with success false, removed false and nothing changed; removed true is only answered after the bone is read back as gone, and bones_removed counts the bones that went (children included). A skeleton that does not load is an error; a failed save makes success false, with saved false and save_error. Work on a project copy (create_editable_skeleton), not engine content.
//   @param skeleton_path - Asset path of the USkeleton, e.g. "/Game/Characters/SK_Hero_Skeleton", as get_skeleton_info (skeleton_path) or create_editable_skeleton (asset_path) returns it.
//   @param bone_name - Exact name of the bone to remove, e.g. "twist_01_l".
//   @param remove_children - true removes every descendant bone too; false (default) keeps the children and re-parents them one level up.
//   @returns { asset_path, bone_name, removed, already_absent, remove_children, bone_count, bones_removed, saved, op: "remove_bone" }
TSharedPtr<FJsonObject> HandleRemoveBone(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, BoneName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bone_name"), BoneName)) { return Missing; }

    bool bRemoveChildren = false;
    Params->TryGetBoolField(TEXT("remove_children"), bRemoveChildren);

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    // Both outcomes report the bone and the bone count the skeleton has left.
    auto BuildPayload = [&](bool bRemoved, bool bAlreadyAbsent) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Payload = Skeleton_RemovalPayload(Skeleton, TEXT("bone_name"), BoneName, bRemoved, bAlreadyAbsent);
        Payload->SetBoolField(TEXT("remove_children"), bRemoveChildren);
        Payload->SetNumberField(TEXT("bone_count"), Skeleton->GetReferenceSkeleton().GetNum());
        Payload->SetStringField(TEXT("op"), TEXT("remove_bone"));
        return Payload;
    };

    // A refusal: the bone is there but is not removed, so removed and already_absent are both false.
    auto Refuse = [&](const FString& Why) -> TSharedPtr<FJsonObject>
    {
        TSharedPtr<FJsonObject> Resp = BuildPayload(/*bRemoved=*/false, /*bAlreadyAbsent=*/false);
        Resp->SetNumberField(TEXT("bones_removed"), 0);
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOutcomeReply(Resp, false, FString::Printf(TEXT("remove_bone: %s"), *Why));
    };

    const FName BoneFName(*BoneName);
    const FReferenceSkeleton& RefBefore = Skeleton->GetReferenceSkeleton();
    // FReferenceSkeletonModifier::Remove walks the RAW bones, so the raw index decides what it can remove.
    const int32 RawIdx = RefBefore.FindRawBoneIndex(BoneFName);

    if (RawIdx == INDEX_NONE)
    {
        if (RefBefore.FindBoneIndex(BoneFName) != INDEX_NONE)
        {
            // A virtual bone is in the final skeleton only; the modifier would leave it in place.
            return Refuse(FString::Printf(TEXT("'%s' is a virtual bone, which this tool does not remove; use remove_virtual_bone. Nothing was changed."), *BoneName));
        }
        // Idempotent: nothing to remove.
        return mcp_common::MakeNoChangeReply(BuildPayload(/*bRemoved=*/false, /*bAlreadyAbsent=*/true), TEXT("FReferenceSkeleton::FindRawBoneIndex and FindBoneIndex found no such bone"));
    }

    // The engine will not remove the only root bone (FReferenceSkeleton::Remove logs an error and returns), so that
    // case is refused here, before anything is recorded or written.
    if (RefBefore.GetRawRefBoneInfo()[RawIdx].ParentIndex == INDEX_NONE)
    {
        int32 RootCount = 0;
        for (const FMeshBoneInfo& Info : RefBefore.GetRawRefBoneInfo())
        {
            if (Info.ParentIndex == INDEX_NONE)
            {
                ++RootCount;
            }
        }
        if (RootCount <= 1)
        {
            return Refuse(FString::Printf(TEXT("'%s' is the only root bone of the skeleton, which the engine refuses to remove. Nothing was changed."), *BoneName));
        }
    }

    const int32 RawCountBefore = RefBefore.GetRawBoneNum();
    Skeleton->Modify();
    {
        FReferenceSkeletonModifier Mod(Skeleton);
        Mod.Remove(BoneFName, bRemoveChildren);
    }

    // Verified, not assumed: the bone must be gone from the rebuilt reference skeleton before it is reported or saved.
    const FReferenceSkeleton& RefAfter = Skeleton->GetReferenceSkeleton();
    if (RefAfter.FindRawBoneIndex(BoneFName) != INDEX_NONE)
    {
        return Refuse(FString::Printf(TEXT("the engine did not remove '%s': it is still in the reference skeleton (see LogAnimation). Nothing was saved."), *BoneName));
    }
    const int32 BonesRemoved = RawCountBefore - RefAfter.GetRawBoneNum();

    FString SaveErr;
    const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);
    TSharedPtr<FJsonObject> Resp = BuildPayload(/*bRemoved=*/true, /*bAlreadyAbsent=*/false);
    Resp->SetNumberField(TEXT("bones_removed"), BonesRemoved);
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("remove_bone"), SaveErr);
}

// ---------------------------------------------------------------------------
// rename_bone
// ---------------------------------------------------------------------------
// MCP:rename_bone - Rename a bone in the reference skeleton of a USkeleton asset and save it. Fails with an error when old_name is not a bone or new_name is already taken; skeletal meshes and animations that use the old name are not updated. A failed save returns success false.
//   @param skeleton_path - USkeleton asset path, e.g. "/Game/Characters/SK_Hero_Skeleton".
//   @param old_name - Current bone name; must exist in the reference skeleton.
//   @param new_name - Desired new bone name (must not already exist)
//   @returns { asset_path, old_name, new_name, renamed: true, not_found: false, already_used: false, bone_count, saved, save_error?, op: "rename_bone" }
TSharedPtr<FJsonObject> HandleRenameBone(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, OldName, NewName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("old_name"), OldName)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("new_name"), NewName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FName OldFName(*OldName);
    const FName NewFName(*NewName);
    const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();

    if (RefSkel.FindBoneIndex(OldFName) == INDEX_NONE)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("rename_bone: bone '%s' not found in skeleton '%s'"),
                *OldName, *Skeleton->GetPathName()));
    }

    if (RefSkel.FindBoneIndex(NewFName) != INDEX_NONE)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("rename_bone: bone name '%s' already in use in skeleton '%s'"),
                *NewName, *Skeleton->GetPathName()));
    }

    Skeleton->Modify();
    {
        FReferenceSkeletonModifier Mod(Skeleton);
        Mod.Rename(OldFName, NewFName);
    }

    FString SaveErr;
    const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);

    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetStringField(TEXT("old_name"), OldName);
    Resp->SetStringField(TEXT("new_name"), NewName);
    Resp->SetBoolField(TEXT("renamed"), true);
    Resp->SetBoolField(TEXT("not_found"), false);
    Resp->SetBoolField(TEXT("already_used"), false);
    Resp->SetNumberField(TEXT("bone_count"), Skeleton->GetReferenceSkeleton().GetNum());
    Resp->SetStringField(TEXT("op"), TEXT("rename_bone"));
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("rename_bone"), SaveErr);
}

// ---------------------------------------------------------------------------
// set_bone_transform
// ---------------------------------------------------------------------------
// MCP:set_bone_transform - Overwrite the local, parent-relative reference-pose transform of an existing bone in a USkeleton asset loaded by path, through FReferenceSkeletonModifier, then save the skeleton. local_transform is written whole: an omitted location or rotation becomes zero and an omitted or zero scale becomes 1, so to change one component read the others with get_bone_transform first. The modifier notifies the skeleton listeners itself, so commit_bone_changes is not needed. Every call writes and saves, even with the same transform. An unknown bone is an error, so not_found is never true in a reply. updated is read back from the bone's raw reference pose; a pose that differs from the one written, or a failed save (save_error, the change kept in memory), makes success false. Only the skeleton changes: skeletal meshes using it keep their own reference pose. Other bone edits: set_bone_parent, rename_bone, add_bone.
//   @param skeleton_path - Asset path of the USkeleton, e.g. "/Game/Characters/SK_Hero_Skeleton".
//   @param bone_name - Name of an existing bone of that skeleton, e.g. "spine_01".
//   @param local_transform - Object {location:[x,y,z], rotation:[pitch,yaw,roll] or {pitch,yaw,roll}, scale:[x,y,z]} relative to the parent bone; the whole transform is written, so an omitted location or rotation becomes zero and an omitted or zero scale becomes 1.
//   @returns { asset_path, bone_name, bone_index, updated, not_found, bone_count, saved, save_error?, op: "set_bone_transform" }
TSharedPtr<FJsonObject> HandleSetBoneTransform(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, BoneName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bone_name"), BoneName)) { return Missing; }

    const TSharedPtr<FJsonObject>* LocalXformObj = nullptr;
    if (!Params->TryGetObjectField(TEXT("local_transform"), LocalXformObj) || !LocalXformObj || !LocalXformObj->IsValid())
    {
        return mcp_common::MissingParameterReply(TEXT("local_transform"));
    }

    FTransform LocalTransform;
    ParseBoneTransformJson(*LocalXformObj, LocalTransform);

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FName BoneFName(*BoneName);
    const int32 BoneIdx = Skeleton->GetReferenceSkeleton().FindBoneIndex(BoneFName);

    if (BoneIdx == INDEX_NONE)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("set_bone_transform: bone '%s' not found in skeleton '%s'"),
                *BoneName, *Skeleton->GetPathName()));
    }

    Skeleton->Modify();
    {
        FReferenceSkeletonModifier Mod(Skeleton);
        Mod.UpdateRefPoseTransform(BoneIdx, LocalTransform);
    }

    // Read back the raw reference pose the modifier writes (the array get_bone_transform reads) after the rebuild.
    const FReferenceSkeleton& RefAfter = Skeleton->GetReferenceSkeleton();
    const int32 RawIdx = RefAfter.FindRawBoneIndex(BoneFName);
    const bool bUpdated = RefAfter.GetRawRefBonePose().IsValidIndex(RawIdx)
        && RefAfter.GetRawRefBonePose()[RawIdx].Equals(LocalTransform, 1.e-4f);

    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetStringField(TEXT("bone_name"), BoneName);
    Resp->SetNumberField(TEXT("bone_index"), BoneIdx);
    Resp->SetBoolField(TEXT("not_found"), false);
    Resp->SetNumberField(TEXT("bone_count"), RefAfter.GetNum());
    Resp->SetStringField(TEXT("op"), TEXT("set_bone_transform"));
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bUpdated, TEXT("set_bone_transform"), TEXT("updated"));
}

// ---------------------------------------------------------------------------
// set_bone_parent
// ---------------------------------------------------------------------------
// MCP:set_bone_parent - Move a bone, with its children, under another parent in the reference skeleton of a USkeleton asset (FReferenceSkeletonModifier::SetParent), or make it an extra root with an empty parent_name, in one undo step, then save the skeleton; no commit_bone_changes is needed. Bones may be re-indexed, so read bone_index (the bone's new index) and re-list with get_skeleton_info (load_full_data=true). Skeletal meshes bound to the skeleton are not changed. Use add_bone to create a bone under a parent, rename_bone to rename, set_bone_transform to move its reference pose. A bone or parent not in the skeleton, or a skeleton that does not load, is an error and nothing changes. The engine refuses a parent that is the bone itself or one of its descendants, and a parent it already has: then updated=false and bone_index -1, still a success, and the unchanged skeleton is saved again. A failed save (always while PIE runs) makes success false, with saved=false and save_error. Edit a project copy (create_editable_skeleton), not engine content.
//   @param skeleton_path - USkeleton asset as a package or object path, e.g. "/Game/Characters/SK_Hero_Skeleton", as get_skeleton_info returns it.
//   @param bone_name - Exact name of the bone to move (case ignored), as get_skeleton_info lists it, e.g. "hand_r".
//   @param parent_name - Exact name of the new parent bone, e.g. "lowerarm_r"; empty or omitted makes the bone a root.
//   @returns { asset_path, bone_name, parent_name, bone_index, updated, not_found, bone_count, saved, save_error?, op: "set_bone_parent" }
TSharedPtr<FJsonObject> HandleSetBoneParent(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, BoneName, ParentNameStr;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bone_name"), BoneName)) { return Missing; }
    Params->TryGetStringField(TEXT("parent_name"), ParentNameStr);

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FName BoneFName(*BoneName);
    const FName ParentFName(ParentNameStr.IsEmpty() ? TEXT("") : *ParentNameStr);
    const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();

    if (RefSkel.FindBoneIndex(BoneFName) == INDEX_NONE)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("set_bone_parent: bone '%s' not found in skeleton '%s'"),
                *BoneName, *Skeleton->GetPathName()));
    }
    if (!ParentNameStr.IsEmpty() && RefSkel.FindBoneIndex(ParentFName) == INDEX_NONE)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("set_bone_parent: parent bone '%s' not found in skeleton '%s'"),
                *ParentNameStr, *Skeleton->GetPathName()));
    }

    Skeleton->Modify();
    int32 NewIndex = INDEX_NONE;
    {
        FReferenceSkeletonModifier Mod(Skeleton);
        NewIndex = Mod.SetParent(BoneFName, ParentFName, /*bAllowMultipleRoots=*/ParentNameStr.IsEmpty());
    }

    FString SaveErr;
    const bool bSaved = Skeleton_MarkDirtyAndSave(Skeleton, SaveErr);

    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetStringField(TEXT("bone_name"), BoneName);
    Resp->SetStringField(TEXT("parent_name"), ParentNameStr);
    Resp->SetNumberField(TEXT("bone_index"), NewIndex);
    Resp->SetBoolField(TEXT("updated"), NewIndex != INDEX_NONE);
    Resp->SetBoolField(TEXT("not_found"), false);
    Resp->SetNumberField(TEXT("bone_count"), Skeleton->GetReferenceSkeleton().GetNum());
    Resp->SetStringField(TEXT("op"), TEXT("set_bone_parent"));
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("set_bone_parent"), SaveErr);
}

// ---------------------------------------------------------------------------
// set_blend_profile_bone
// ---------------------------------------------------------------------------
// MCP:set_blend_profile_bone - Set the blend scale of one bone (not its children) in a blend profile of a USkeleton asset, creating the profile when it does not exist yet (there is no separate create tool), in one undo step, then save the skeleton. Blend profiles let blends and montages weight bones differently; delete a whole profile with remove_blend_profile. Idempotent: the same scale again rewrites the same value and saves. Writing the profile's default scale (1 for a new weight profile) removes the bone's entry, as the editor does; stored_scale reads the value back, and updated is false (success false) when it differs from scale. A skeleton that does not load, a bone_name that is not in the skeleton, or a missing profile with create_if_missing false is an error and nothing changes; a failed save makes success false, with saved false and save_error. Work on a project copy (create_editable_skeleton), not engine content.
//   @param skeleton_path - Asset path of the USkeleton, e.g. "/Game/Characters/SK_Hero_Skeleton", as get_skeleton_info (skeleton_path) or create_editable_skeleton (asset_path) returns it.
//   @param profile_name - Name of the blend profile on that skeleton, e.g. "UpperBody"; created when absent and create_if_missing is true.
//   @param bone_name - Exact name of a bone in the skeleton's reference skeleton, e.g. "spine_01".
//   @param scale - Blend scale for that bone, a float such as 0.5; it is not clamped (weight profiles usually use 0 to 1).
//   @param create_if_missing - true (default) creates the profile when the skeleton has none of that name; false makes a missing profile an error.
//   @returns { asset_path, profile_name, bone_name, scale, stored_scale, updated, created_profile, saved, save_error?, op: "set_blend_profile_bone" }
TSharedPtr<FJsonObject> HandleSetBlendProfileBone(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, ProfileName, BoneName;
    double ScaleDouble = 1.0;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("profile_name"), ProfileName)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bone_name"), BoneName)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredNumber(Params, TEXT("scale"), ScaleDouble)) { return Missing; }

    bool bCreateIfMissing = true;
    Params->TryGetBoolField(TEXT("create_if_missing"), bCreateIfMissing);

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FName ProfileFName(*ProfileName);
    const FName BoneFName(*BoneName);
    const float Scale = (float)ScaleDouble;

    if (Skeleton->GetReferenceSkeleton().FindBoneIndex(BoneFName) == INDEX_NONE)
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Bone '%s' not found in skeleton"), *BoneName));

    bool bCreatedProfile = false;
    UBlendProfile* Profile = Skeleton->GetBlendProfile(ProfileFName);
    if (!Profile)
    {
        if (!bCreateIfMissing)
            return mcp_common::MakeErrorReply(
                FString::Printf(TEXT("Blend profile '%s' not found (and create_if_missing=false)"), *ProfileName));
        Profile = Skeleton->CreateNewBlendProfile(ProfileFName);
        bCreatedProfile = (Profile != nullptr);
        if (!Profile)
            return mcp_common::MakeErrorReply(
                FString::Printf(TEXT("Failed to create blend profile '%s'"), *ProfileName));
    }

    Skeleton->Modify();
    Profile->Modify();
    // SetBoneBlendScale(name, scale, bRecurse, bCreate) — the bCreate=true lets
    // us write a scale to a bone that has no entry yet without manual bookkeeping.
    Profile->SetBoneBlendScale(BoneFName, Scale, /*bRecurse=*/false, /*bCreate=*/true);

    // Read back: the profile now gives the bone the requested scale (the default scale, when the entry was dropped).
    const float StoredScale = Profile->GetBoneBlendScale(BoneFName);
    const bool bUpdated = FMath::IsNearlyEqual(StoredScale, Scale);

    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetStringField(TEXT("profile_name"), ProfileName);
    Resp->SetStringField(TEXT("bone_name"), BoneName);
    Resp->SetNumberField(TEXT("scale"), Scale);
    Resp->SetBoolField(TEXT("created_profile"), bCreatedProfile);
    Resp->SetNumberField(TEXT("stored_scale"), StoredScale);
    Resp->SetStringField(TEXT("op"), TEXT("set_blend_profile_bone"));
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bUpdated, TEXT("set_blend_profile_bone"), TEXT("updated"));
}

// ---------------------------------------------------------------------------
// commit_bone_changes
// ---------------------------------------------------------------------------
// MCP:commit_bone_changes - Mark a skeleton dirty + save it. YOU DO NOT NEED THIS after add_bone / remove_bone / rename_bone / set_bone_transform: each of those already notifies the skeleton's listeners on its own. It exists for the cases those do not cover -- batched mutations made outside the modifier, or an asset import that never went through one (interop with other tools).
//   @param skeleton_path - Path to the USkeleton asset
//   @param force - If true, mark dirty and save even when no-op (default true)
//   @returns { asset_path, committed, force, bone_count, saved, op: "commit_bone_changes" }
//   NOTE (impl): listeners are auto-refreshed by the FReferenceSkeletonModifier destructor (RebuildRefSkeleton
//   broadcasts OnReferenceSkeletonChanged via USkeleton::HandleReferenceSkeletonChange).
TSharedPtr<FJsonObject> HandleCommitBoneChanges(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    bool bForce = true;
    Params->TryGetBoolField(TEXT("force"), bForce);

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    // The FReferenceSkeletonModifier destructor already triggers
    // RebuildRefSkeleton + HandleReferenceSkeletonChange on every bone mutation,
    // so after add_bone/remove_bone/rename_bone/set_bone_transform the delegate
    // OnReferenceSkeletonChanged has already fired. This command is the
    // "after-batch-save" hook: it just marks dirty + saves when requested.
    if (bForce)
    {
        Skeleton->Modify();
        Skeleton->MarkPackageDirty();
    }

    FString SaveErr;
    const bool bSaved = bForce
        ? mcp_common::SaveAssetPackage(Skeleton->GetOutermost(), Skeleton, SaveErr)
        : true;

    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetBoolField(TEXT("committed"), true);
    Resp->SetBoolField(TEXT("force"), bForce);
    Resp->SetNumberField(TEXT("bone_count"), Skeleton->GetReferenceSkeleton().GetNum());
    Resp->SetStringField(TEXT("op"), TEXT("commit_bone_changes"));
    if (bForce && !bSaved)
    {
        Resp->SetStringField(TEXT("save_error"), SaveErr);
    }
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("commit_bone_changes"));
}

// ===========================================================================
// CRUD inverses — remove_anim_curve_name (of add_anim_curve_name), remove_blend_profile
// (of set_blend_profile_bone) and get_bone_transform (of set_bone_transform).

// ---------------------------------------------------------------------------
// remove_anim_curve_name
// ---------------------------------------------------------------------------
// MCP:remove_anim_curve_name - Unregister a curve name from the curve metadata of a USkeleton asset (USkeleton::RemoveCurveMetaData), in one undo step, then save the skeleton. Inverse of add_anim_curve_name. It removes only the skeleton's registration: keyed curves of that name on animation sequences stay, and those are removed with remove_anim_curve (or renamed with rename_anim_curve). Idempotent: a name that is not registered changes and saves nothing and returns removed false and already_absent true. present is read back after the removal and curve_names lists what remains. A skeleton that does not load is an error; a name still present, or a failed save (saved false, save_error), makes success false.
//   @param skeleton_path - Asset path of the USkeleton, e.g. "/Game/Characters/SK_Hero_Skeleton", as get_skeleton_info (skeleton_path) returns it.
//   @param curve_name - The registered curve name to remove, exact as listed in curve_names, e.g. "Curve_Example".
//   @returns { asset_path, curve_name, removed, already_absent, present, curve_count, curve_names, saved }
TSharedPtr<FJsonObject> HandleRemoveAnimCurveName(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, CurveName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("curve_name"), CurveName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FName CurveFName(*CurveName);

    // Enumerate current curve metadata names (mirrors add_anim_curve_name's
    // GetCurveMetaDataNames verification path).
    auto BuildNames = [&]() -> TArray<TSharedPtr<FJsonValue>>
    {
        TArray<FName> Names;
        Skeleton->GetCurveMetaDataNames(Names);
        TArray<TSharedPtr<FJsonValue>> Out;
        Out.Reserve(Names.Num());
        for (const FName& N : Names)
        {
            Out.Add(MakeShared<FJsonValueString>(N.ToString()));
        }
        return Out;
    };

    // Presence check up front so removal is idempotent (RemoveCurveMetaData
    // already returns false when absent, but we skip the transaction/save churn).
    TArray<FName> PreNames;
    Skeleton->GetCurveMetaDataNames(PreNames);
    const bool bPresentBefore = PreNames.Contains(CurveFName);

    if (!bPresentBefore)
    {
        // Idempotent: nothing to remove.
        TSharedPtr<FJsonObject> Resp = Skeleton_RemovalPayload(Skeleton, TEXT("curve_name"), CurveName, /*bRemoved=*/false, /*bAlreadyAbsent=*/true);
        Resp->SetBoolField(TEXT("present"), false);
        Resp->SetNumberField(TEXT("curve_count"), PreNames.Num());
        Resp->SetArrayField(TEXT("curve_names"), BuildNames());
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOkReply(Resp);
    }

    Skeleton->Modify();
    // USkeleton::RemoveCurveMetaData(FName) is ENGINE_API but #if WITH_EDITOR only
    // (Skeleton.h, inside the 413-464 editor block) — its twin AddCurveMetaData
    // is NOT gated, so the mirror is asymmetric. The symbol does not exist in a
    // non-editor build, so the call must be guarded. Honest gate outside the editor.
    // Returns true if the entry existed and was removed.
    const bool bEngineRemoved = Skeleton->RemoveCurveMetaData(CurveFName);

    // Verify absent by re-enumerating (symmetric with add_anim_curve_name): removed needs the engine's yes AND the
    // name gone from the curve metadata.
    TArray<FName> PostNames;
    Skeleton->GetCurveMetaDataNames(PostNames);
    const bool bPresentAfter = PostNames.Contains(CurveFName);
    const bool bRemoved = bEngineRemoved && !bPresentAfter;

    TSharedPtr<FJsonObject> Resp = Skeleton_RemovalPayload(Skeleton, TEXT("curve_name"), CurveName, bRemoved, /*bAlreadyAbsent=*/false);
    Resp->SetBoolField(TEXT("present"), bPresentAfter);
    Resp->SetNumberField(TEXT("curve_count"), PostNames.Num());
    Resp->SetArrayField(TEXT("curve_names"), BuildNames());
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bRemoved, TEXT("remove_anim_curve_name"), TEXT("removed"));
}

// ---------------------------------------------------------------------------
// remove_blend_profile
// ---------------------------------------------------------------------------
// MCP:remove_blend_profile - Remove a WHOLE UBlendProfile from a skeleton (idempotent). Inverse of set_blend_profile_bone, which is what implicitly CREATES a profile -- there is no separate create_blend_profile to undo. removed is read back; a profile still on the skeleton or a failed save makes success false.
//   @param skeleton_path - Path to the USkeleton asset
//   @param profile_name - Name of the UBlendProfile to remove
//   @returns { asset_path, profile_name, removed, already_absent, profile_count, profile_names, saved }
TSharedPtr<FJsonObject> HandleRemoveBlendProfile(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, ProfileName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("profile_name"), ProfileName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    // Skeleton->BlendProfiles is a public UPROPERTY(Instanced)
    // TArray<TObjectPtr<UBlendProfile>> (Skeleton.h). There is no
    // RemoveBlendProfile accessor, so remove Engine-only: resolve via the
    // canonical GetBlendProfile lookup (the same accessor set_blend_profile_bone
    // uses), drop it from the array, and mark it garbage.

    // Both outcomes report the profile and the blend profiles the skeleton has left.
    auto BuildPayload = [&](bool bRemoved, bool bAlreadyAbsent) -> TSharedPtr<FJsonObject>
    {
        TArray<TSharedPtr<FJsonValue>> Names;
        for (const UBlendProfile* BP : Skeleton->BlendProfiles)
        {
            if (BP)
            {
                Names.Add(MakeShared<FJsonValueString>(BP->GetName()));
            }
        }
        TSharedPtr<FJsonObject> Resp = Skeleton_RemovalPayload(Skeleton, TEXT("profile_name"), ProfileName, bRemoved, bAlreadyAbsent);
        Resp->SetNumberField(TEXT("profile_count"), Skeleton->BlendProfiles.Num());
        Resp->SetArrayField(TEXT("profile_names"), Names);
        return Resp;
    };

    const FName ProfileFName(*ProfileName);
    UBlendProfile* Profile = Skeleton->GetBlendProfile(ProfileFName);

    if (!Profile)
    {
        // Idempotent: nothing to remove.
        TSharedPtr<FJsonObject> Resp = BuildPayload(/*bRemoved=*/false, /*bAlreadyAbsent=*/true);
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOkReply(Resp);
    }

    Skeleton->Modify();
    Skeleton->BlendProfiles.Remove(Profile);
    // The profile is a UPROPERTY(Instanced) subobject outered to the skeleton;
    // drop the last reference so it is not resaved into the package.
    Profile->MarkAsGarbage();

    // Read back: the profile is off the skeleton's list and its name no longer resolves.
    const bool bRemoved = !Skeleton->BlendProfiles.Contains(Profile) && Skeleton->GetBlendProfile(ProfileFName) == nullptr;
    TSharedPtr<FJsonObject> Resp = BuildPayload(bRemoved, /*bAlreadyAbsent=*/false);
    return Skeleton_SaveCheckedReply(Skeleton, Resp, bRemoved, TEXT("remove_blend_profile"), TEXT("removed"));
}

// ---------------------------------------------------------------------------
// get_bone_transform
// ---------------------------------------------------------------------------
// MCP:get_bone_transform - Read the LOCAL reference-pose transform of a bone (parent-relative, not component space). Exact inverse of set_bone_transform: it reads the same raw ref-pose array that one writes, so a read-modify-write round trip is lossless.
//   @param skeleton_path - Path to the USkeleton asset
//   @param bone_name - Bone to read
//   @returns { asset_path, bone_name, bone_index, found, location:[x,y,z], rotation:[p,y,r], scale:[x,y,z], bone_count, op: "get_bone_transform" }
//   NOTE (impl): the array is the one FReferenceSkeletonModifier::UpdateRefPoseTransform writes.
TSharedPtr<FJsonObject> HandleGetBoneTransform(const TSharedPtr<FJsonObject>& Params)
{
    FString SkeletonPath, BoneName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("skeleton_path"), SkeletonPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bone_name"), BoneName)) { return Missing; }

    USkeleton* Skeleton = nullptr;
    if (TSharedPtr<FJsonObject> Error = AnimAssetUtils::LoadFlexibleOrError(SkeletonPath, TEXT("skeleton"), Skeleton)) { return Error; }

    const FReferenceSkeleton& RefSkel = Skeleton->GetReferenceSkeleton();
    const FName BoneFName(*BoneName);
    // Resolve against the RAW name->index map (ReferenceSkeleton.h), which is
    // the correct basis for GetRawRefBonePose (the RAW array). This is the pose
    // set_bone_transform mutates via UpdateRefPoseTransform (RawRefBonePose[idx],
    // ReferenceSkeleton.h). Virtual bones have no raw entry -> INDEX_NONE here,
    // which is honest: they carry no reference-pose transform to read.
    const int32 BoneIdx = RefSkel.FindRawBoneIndex(BoneFName);

    if (BoneIdx == INDEX_NONE)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("get_bone_transform: bone '%s' not found (or is a virtual bone with no raw ref-pose) in skeleton '%s'"),
                *BoneName, *Skeleton->GetPathName()));
    }

    // Read the symmetric array (ReferenceSkeleton.h).
    const TArray<FTransform>& RawPose = RefSkel.GetRawRefBonePose();
    if (!RawPose.IsValidIndex(BoneIdx))
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("get_bone_transform: bone '%s' has no raw ref-pose entry (index %d of %d)"),
                *BoneName, BoneIdx, RawPose.Num()));
    }

    const FTransform& Xform = RawPose[BoneIdx];
    const FVector Loc = Xform.GetLocation();
    const FRotator Rot = Xform.GetRotation().Rotator();
    const FVector Scl = Xform.GetScale3D();

    // Emit the same array layout ParseBoneTransformJson consumes so the payload
    // round-trips straight back into set_bone_transform: location [x,y,z],
    // rotation [pitch,yaw,roll], scale [x,y,z].
    TSharedPtr<FJsonObject> Resp = Skeleton_NewPayload(Skeleton);
    Resp->SetStringField(TEXT("bone_name"), BoneName);
    Resp->SetNumberField(TEXT("bone_index"), BoneIdx);
    Resp->SetBoolField(TEXT("found"), true);
    Resp->SetArrayField(TEXT("location"), mcp_common::VectorToJsonArray(Loc));
    Resp->SetArrayField(TEXT("rotation"), mcp_common::RotatorToJsonArray(Rot));
    Resp->SetArrayField(TEXT("scale"), mcp_common::VectorToJsonArray(Scl));
    Resp->SetNumberField(TEXT("bone_count"), RefSkel.GetNum());
    Resp->SetStringField(TEXT("op"), TEXT("get_bone_transform"));
    return mcp_common::MakeOkReply(Resp);
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("add_anim_slot_group"), &HandleAddAnimSlotGroup },
    { TEXT("add_bone"), &HandleAddBone },
    { TEXT("add_skeleton_socket"), &HandleAddSkeletonSocket },
    { TEXT("add_virtual_bone"), &HandleAddVirtualBone },
    { TEXT("commit_bone_changes"), &HandleCommitBoneChanges },
    { TEXT("create_editable_skeleton"), &HandleCreateEditableSkeleton },
    { TEXT("get_bone_transform"), &HandleGetBoneTransform },
    { TEXT("remove_anim_curve_name"), &HandleRemoveAnimCurveName },
    { TEXT("remove_anim_slot_group"), &HandleRemoveAnimSlotGroup },
    { TEXT("remove_blend_profile"), &HandleRemoveBlendProfile },
    { TEXT("remove_bone"), &HandleRemoveBone },
    { TEXT("remove_skeleton_socket"), &HandleRemoveSkeletonSocket },
    { TEXT("remove_virtual_bone"), &HandleRemoveVirtualBone },
    { TEXT("rename_bone"), &HandleRenameBone },
    { TEXT("set_blend_profile_bone"), &HandleSetBlendProfileBone },
    { TEXT("set_bone_parent"), &HandleSetBoneParent },
    { TEXT("set_bone_transform"), &HandleSetBoneTransform },
};
} // namespace UEAgentSkeletonCommands
