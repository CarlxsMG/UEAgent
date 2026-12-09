// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"

#include "EditorAssetLibrary.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "Misc/PackageName.h"
#include "Kismet2/KismetEditorUtilities.h"

// Control Rig blueprint (ControlRigDeveloper). UControlRigBlueprint : URigVMBlueprint.
#include "ControlRigBlueprintLegacy.h"

// RigVM model + controller (RigVMDeveloper). GetController/GetDefaultModel are
// inherited on URigVMBlueprint; the model read API lives in these headers.
#include "RigVMModel/RigVMController.h"
#include "RigVMModel/RigVMGraph.h"
#include "RigVMModel/RigVMNode.h"
#include "RigVMModel/RigVMPin.h"
#include "RigVMModel/RigVMLink.h"
#include "RigVMModel/Nodes/RigVMUnitNode.h"

// Rig unit structs (ControlRig module). StaticStruct() of each is the node type
// passed to URigVMController::AddUnitNode.
#include "Units/Execution/RigUnit_BeginExecution.h"
#include "Units/Execution/RigUnit_PrepareForExecution.h"
#include "Units/Hierarchy/RigUnit_GetTransform.h"
#include "Units/Hierarchy/RigUnit_SetTransform.h"
#include "Units/Highlevel/Hierarchy/RigUnit_AimBone.h"
#include "Units/Highlevel/Hierarchy/RigUnit_TwoBoneIKSimple.h"

/**
 * Control Rig RigVM solver-graph authoring commands.
 *
 * They EXTEND the Control Rig hierarchy commands (UEAgentControlRigCommands) with the RigVM logic graph that
 * actually solves the rig, authoring the graph entirely headless via the engine's own scripting path:
 *   - UControlRigBlueprint (ControlRigBlueprintLegacy.h) is a URigVMBlueprint (RigVMBlueprintLegacy.h,
 *     RigVMDeveloper), loaded with mcp_common::LoadAssetOrSoftPath like control_rig_path elsewhere.
 *   - URigVMController* Controller = CRBP->GetController();  // controller for the
 *     default model (GetController/GetDefaultModel inherited from URigVMBlueprint).
 *   - URigVMGraph* Model = CRBP->GetDefaultModel();          // for reads.
 *   - Controller->AddUnitNode(UScriptStruct*, "Execute", Pos, Name) adds a rig unit
 *     node; SetPinDefaultValue / AddLink / RemoveNode mutate the graph.
 * Each mutation recompiles the blueprint (FKismetEditorUtilities::CompileBlueprint)
 * and persists the package to disk, then reads the model back for verification.
 *
 * Supported rig-unit node types (name -> UScriptStruct via StaticStruct()):
 *   "BeginExecution"      FRigUnit_BeginExecution      (Units/Execution)
 *   "PrepareForExecution" FRigUnit_PrepareForExecution (Units/Execution)
 *   "GetTransform"        FRigUnit_GetTransform        (Units/Hierarchy)
 *   "SetTransform"        FRigUnit_SetTransform        (Units/Hierarchy)
 *   "AimBone"             FRigUnit_AimBone             (Units/Highlevel/Hierarchy)
 *   "TwoBoneIKSimple"     FRigUnit_TwoBoneIKSimple     (Units/Highlevel/Hierarchy)
 */
namespace UEAgentRigVMCommands
{

// MCP-DOMAIN: Animation

namespace
{
    /** The control rig blueprint at RigPath. Null on success, else the error reply. */
    TSharedPtr<FJsonObject> RigVM_LoadBlueprint(const FString& RigPath, UControlRigBlueprint*& OutBlueprint)
    {
        OutBlueprint = mcp_common::LoadAssetOrSoftPath<UControlRigBlueprint>(RigPath);
        if (!OutBlueprint)
        {
            return mcp_common::MakeErrorReply(
                FString::Printf(TEXT("Could not load control rig blueprint: %s"), *RigPath));
        }
        return nullptr;
    }

    /** The control rig blueprint at RigPath and its RigVM controller. Null on success, else the error reply. */
    TSharedPtr<FJsonObject> RigVM_LoadController(const FString& RigPath, UControlRigBlueprint*& OutBlueprint,
        URigVMController*& OutController)
    {
        if (TSharedPtr<FJsonObject> Error = RigVM_LoadBlueprint(RigPath, OutBlueprint))
        {
            return Error;
        }
        OutController = OutBlueprint->GetController();
        if (!OutController)
        {
            return mcp_common::MakeErrorReply(TEXT("Could not get RigVM controller for the control rig"));
        }
        return nullptr;
    }

    /** Recompiles the rig blueprint, then saves its package; true when the package reached disk. */
    bool RigVM_CompileAndSave(UControlRigBlueprint* CRBP, FString& OutSaveError)
    {
        FKismetEditorUtilities::CompileBlueprint(CRBP, EBlueprintCompileOptions::SkipGarbageCollection);
        return mcp_common::SaveAssetPackage(CRBP->GetOutermost(), CRBP, OutSaveError);
    }

    /**
     * What a failed AddLink has to leave as it was in Graph, as one comparable string: its structure hash
     * (URigVMGraph::GetStructureHash: the names of its nodes and the names, types and directions of their pins),
     * plus what that hash leaves out, its links by pin path and every pin's default value and expansion. Sorted,
     * so a link the cancel put back at another index of the graph's link array still compares equal.
     */
    FString RigVM_GraphFingerprint(const URigVMGraph* Graph)
    {
        if (!Graph)
        {
            return FString();
        }
        TArray<FString> Entries;
        for (const URigVMLink* Link : Graph->GetLinks())
        {
            if (Link)
            {
                Entries.Add(FString::Printf(TEXT("link %s -> %s"), *Link->GetSourcePinPath(), *Link->GetTargetPinPath()));
            }
        }
        for (const URigVMNode* Node : Graph->GetNodes())
        {
            if (!Node)
            {
                continue;
            }
            for (const URigVMPin* Pin : Node->GetAllPinsRecursively())
            {
                if (Pin)
                {
                    Entries.Add(FString::Printf(TEXT("pin %s = %s%s"), *Pin->GetPinPath(), *Pin->GetDefaultValue(),
                        Pin->IsExpanded() ? TEXT(" (expanded)") : TEXT("")));
                }
            }
        }
        // Case-sensitive, so that no two entries compare equal and the order is the same on every call.
        Entries.Sort([](const FString& A, const FString& B) { return A.Compare(B, ESearchCase::CaseSensitive) < 0; });
        return FString::Printf(TEXT("structure %u\n"), Graph->GetStructureHash()) + FString::Join(Entries, TEXT("\n"));
    }

    /** A reply that opens with the rig blueprint's asset_path. */
    TSharedPtr<FJsonObject> RigVM_StartReply(const UControlRigBlueprint* CRBP)
    {
        TSharedPtr<FJsonObject> Resp = MakeShared<FJsonObject>();
        Resp->SetStringField(TEXT("asset_path"), CRBP->GetPathName());
        return Resp;
    }

    /** Map a supported node-type label to its rig-unit UScriptStruct (nullptr if unknown). */
    UScriptStruct* RigVMNodeTypeToStruct(const FString& In)
    {
        const FString Lower = In.ToLower();
        if (Lower == TEXT("beginexecution") ||
            Lower == TEXT("forwardssolve") ||
            Lower == TEXT("forwardsolve"))      return FRigUnit_BeginExecution::StaticStruct();
        if (Lower == TEXT("prepareforexecution") ||
            Lower == TEXT("construction") ||
            Lower == TEXT("setup"))             return FRigUnit_PrepareForExecution::StaticStruct();
        if (Lower == TEXT("gettransform")) { return FRigUnit_GetTransform::StaticStruct(); }
        if (Lower == TEXT("settransform")) { return FRigUnit_SetTransform::StaticStruct(); }
        if (Lower == TEXT("aimbone") ||
            Lower == TEXT("aim"))               return FRigUnit_AimBone::StaticStruct();
        if (Lower == TEXT("twoboneiksimple") ||
            Lower == TEXT("twoboneik"))         return FRigUnit_TwoBoneIKSimple::StaticStruct();
        return nullptr;
    }

    /** Direction enum -> stable label. */
    FString PinDirectionToString(ERigVMPinDirection Dir)
    {
        switch (Dir)
        {
            case ERigVMPinDirection::Input:   return TEXT("Input");
            case ERigVMPinDirection::Output:  return TEXT("Output");
            case ERigVMPinDirection::IO:      return TEXT("IO");
            case ERigVMPinDirection::Visible: return TEXT("Visible");
            case ERigVMPinDirection::Hidden:  return TEXT("Hidden");
            default:                          return TEXT("Invalid");
        }
    }

    /**
     * Serialize one URigVMNode into a JSON object: name, title, type, pin_count
     * plus a pins[] array of {name, path, direction, is_execute} so callers can
     * discover the exact pin paths (e.g. the execution pin) for wiring AddLink.
     */
    TSharedPtr<FJsonObject> NodeToJson(URigVMNode* Node)
    {
        TSharedPtr<FJsonObject> Obj = MakeShared<FJsonObject>();
        if (!Node)
        {
            return Obj;
        }
        Obj->SetStringField(TEXT("name"), Node->GetName());
        // The path set_properties and get_properties take for the node's own settings.
        Obj->SetStringField(TEXT("object_path"), Node->GetPathName());
        Obj->SetStringField(TEXT("title"), Node->GetNodeTitle());

        FString TypeName;
        if (URigVMUnitNode* UnitNode = Cast<URigVMUnitNode>(Node))
        {
            if (UScriptStruct* SS = UnitNode->GetScriptStruct())
            {
                TypeName = SS->GetName();
            }
        }
        if (TypeName.IsEmpty())
        {
            TypeName = Node->GetClass()->GetName();
        }
        Obj->SetStringField(TEXT("type"), TypeName);

        const TArray<URigVMPin*>& Pins = Node->GetPins();
        Obj->SetNumberField(TEXT("pin_count"), Pins.Num());

        TArray<TSharedPtr<FJsonValue>> PinArr;
        for (URigVMPin* Pin : Pins)
        {
            if (!Pin)
            {
                continue;
            }
            TSharedPtr<FJsonObject> PinObj = MakeShared<FJsonObject>();
            PinObj->SetStringField(TEXT("name"), Pin->GetName());
            PinObj->SetStringField(TEXT("path"), Pin->GetPinPath(/*bUseNodePath*/ true));
            PinObj->SetStringField(TEXT("direction"), PinDirectionToString(Pin->GetDirection()));
            PinObj->SetBoolField(TEXT("is_execute"), Pin->IsExecuteContext());
            if (!Pin->IsExecuteContext())
            {
                PinObj->SetStringField(TEXT("default_value"), Pin->GetDefaultValue());
            }
            // The pins at the other end of this pin's links, as node name and pin path below the node.
            TArray<TSharedPtr<FJsonValue>> Linked;
            TArray<URigVMPin*> Others = Pin->GetLinkedSourcePins();
            Others.Append(Pin->GetLinkedTargetPins());
            for (const URigVMPin* Other : Others)
            {
                if (Other && Other->GetNode())
                {
                    TSharedPtr<FJsonObject> End = MakeShared<FJsonObject>();
                    End->SetStringField(TEXT("node_id"), Other->GetNode()->GetName());
                    End->SetStringField(TEXT("pin_name"), Other->GetSegmentPath(/*bIncludeRootPin*/ true));
                    Linked.Add(MakeShared<FJsonValueObject>(End));
                }
            }
            PinObj->SetArrayField(TEXT("linked_to"), Linked);
            PinArr.Add(MakeShared<FJsonValueObject>(PinObj));
        }
        Obj->SetArrayField(TEXT("pins"), PinArr);
        return Obj;
    }
}

// ---------------------------------------------------------------------------
// add_rigvm_node
// ---------------------------------------------------------------------------
// MCP:add_rigvm_node - Add a rig-unit node of node_type to the main RigVM graph of a Control Rig Blueprint loaded by asset path, at position (default 0, 0), then compile and save the rig. Types match case-insensitively (ForwardsSolve means BeginExecution, Setup means PrepareForExecution); any other is an error. node_name is only a request: a taken name gets a unique suffix (the reply has the real one), and every call adds one more node. An event node the graph already has (BeginExecution, PrepareForExecution) is not added twice: when node_name is its name the call succeeds with already_exists=true and saved=false, nothing compiled or saved, otherwise it is an error. A failed save makes success false with save_error, the node kept in memory. Refused during PIE unless force=true. Next: add_rigvm_link to wire it, set_rigvm_pin_default for inputs, get_rigvm_graph for pin paths; the inverse is remove_rigvm_node.
//   @retired add_graph_node - asset_path=<Control Rig>, node_type=<BeginExecution, PrepareForExecution, GetTransform, SetTransform, AimBone or TwoBoneIKSimple>, node_name=<name>, node_position=[x, y]
//   @param control_rig_path - Asset path of the UControlRigBlueprint, e.g. "/Game/Rigs/CR_Mannequin".
//   @param node_type - BeginExecution, PrepareForExecution, GetTransform, SetTransform, AimBone, or TwoBoneIKSimple
//   @param node_name - Optional node name to ask for; defaults to the rig-unit struct name, and a name already in the graph gets a unique suffix.
//   @param position - Optional [x, y] editor graph position
//   @returns { asset_path: string, node_name: string, node_title: string, node_type: string, pin_count: int, node_count: int, saved: bool, already_exists: bool, changed?: bool, save_error: string }
TSharedPtr<FJsonObject> HandleAddRigVMNode(const TSharedPtr<FJsonObject>& Params)
{
    FString RigPath, NodeType;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("control_rig_path"), RigPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("node_type"), NodeType, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    UScriptStruct* UnitStruct = RigVMNodeTypeToStruct(NodeType);
    if (!UnitStruct)
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Unsupported node_type '%s' (expected one of: BeginExecution, PrepareForExecution, GetTransform, SetTransform, AimBone, TwoBoneIKSimple)"), *NodeType));

    UControlRigBlueprint* CRBP = nullptr;
    URigVMController* Controller = nullptr;
    if (TSharedPtr<FJsonObject> Error = RigVM_LoadController(RigPath, CRBP, Controller))
    {
        return Error;
    }

    FString NodeName;
    Params->TryGetStringField(TEXT("node_name"), NodeName);

    FVector2D Position(0.0, 0.0);
    if (Params->HasField(TEXT("position")))
    {
        const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
        if (Params->TryGetArrayField(TEXT("position"), Arr) && Arr && Arr->Num() >= 2)
        {
            Position.X = (*Arr)[0]->AsNumber();
            Position.Y = (*Arr)[1]->AsNumber();
        }
    }

    URigVMUnitNode* NewNode = Controller->AddUnitNode(
        UnitStruct, TEXT("Execute"), Position, NodeName,
        /*bSetupUndoRedo*/ false, /*bPrintPythonCommand*/ false);

    if (!NewNode)
    {
        // Idempotent: the event node the graph already has, when node_name is its name. A node of another
        // type under that name is not the requested node, so it stays an error.
        URigVMGraph* Model = CRBP->GetDefaultModel();
        if (Model && !NodeName.IsEmpty())
        {
            for (URigVMNode* ExistingNode : Model->GetNodes())
            {
                const URigVMUnitNode* ExistingUnit = Cast<URigVMUnitNode>(ExistingNode);
                if (ExistingUnit && ExistingUnit->GetName() == NodeName && ExistingUnit->GetScriptStruct() == UnitStruct)
                {
                    // Nothing was added, so nothing is compiled or saved.
                    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
                    Resp->SetStringField(TEXT("node_name"), ExistingUnit->GetName());
                    Resp->SetStringField(TEXT("node_title"), ExistingUnit->GetNodeTitle());
                    Resp->SetStringField(TEXT("node_type"), UnitStruct->GetName());
                    Resp->SetNumberField(TEXT("pin_count"), ExistingUnit->GetPins().Num());
                    Resp->SetNumberField(TEXT("node_count"), Model->GetNodes().Num());
                    Resp->SetBoolField(TEXT("saved"), false);
                    Resp->SetBoolField(TEXT("already_exists"), true);
                    return mcp_common::MakeNoChangeReply(Resp,
                        TEXT("URigVMGraph::GetNodes has a unit node with this name and rig-unit struct"));
                }
            }
        }
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("AddUnitNode failed for node_type '%s'"), *NodeType));
    }

    FString SaveErr;
    const bool bSaved = RigVM_CompileAndSave(CRBP, SaveErr);

    URigVMGraph* Model = CRBP->GetDefaultModel();

    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
    Resp->SetStringField(TEXT("node_name"), NewNode->GetName());          // ACTUAL graph node name
    Resp->SetStringField(TEXT("node_title"), NewNode->GetNodeTitle());
    Resp->SetStringField(TEXT("node_type"), UnitStruct->GetName());
    Resp->SetNumberField(TEXT("pin_count"), NewNode->GetPins().Num());
    Resp->SetNumberField(TEXT("node_count"), Model ? Model->GetNodes().Num() : 0);
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("add_rigvm_node"), SaveErr);
}

// ---------------------------------------------------------------------------
// set_rigvm_pin_default
// ---------------------------------------------------------------------------
// MCP:set_rigvm_pin_default - Set the default value of a pin in the main RigVM graph of a Control Rig Blueprint (URigVMController::SetPinDefaultValue, no undo entry), then compile and save it. A value that does not land (set false, current_value read back) is an error, and then nothing is compiled or saved.
//   @retired set_pin_default_value - asset_path=<Control Rig>, node_id=<NodeName>, pin_name=<pin path below the node>, value=<export text>
//   @param control_rig_path - Asset path of the UControlRigBlueprint, e.g. "/Game/Rigs/CR_Mannequin".
//   @param pin_path - Pin path NodeName.PinName, e.g. SetTransform.bInitial
//   @param value - Value in UE export-text form, e.g. "true", "1.0" or "(X=0.0,Y=0.0,Z=1.0)"; array pins are resized to the given element count.
//   @returns { asset_path: string, pin_path: string, value: string, set: bool, pin_found: bool, current_value: string, saved: bool, save_error: string }
TSharedPtr<FJsonObject> HandleSetRigVMPinDefault(const TSharedPtr<FJsonObject>& Params)
{
    FString RigPath, PinPath, Value;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("control_rig_path"), RigPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("pin_path"), PinPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("value"), Value, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    UControlRigBlueprint* CRBP = nullptr;
    URigVMController* Controller = nullptr;
    if (TSharedPtr<FJsonObject> Error = RigVM_LoadController(RigPath, CRBP, Controller))
    {
        return Error;
    }

    const bool bWritten = Controller->SetPinDefaultValue(
        PinPath, Value, /*bResizeArrays*/ true, /*bSetupUndoRedo*/ false);

    // Read back the actual default value to verify (some 5.7 setters return false on success).
    URigVMGraph* Model = CRBP->GetDefaultModel();
    FString ReadBack;
    bool bPinFound = false;
    if (Model)
    {
        if (URigVMPin* Pin = Model->FindPin(PinPath))
        {
            bPinFound = true;
            ReadBack = Pin->GetDefaultValue();
        }
    }
    const bool bSet = bWritten || (bPinFound && ReadBack == Value);

    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
    Resp->SetStringField(TEXT("pin_path"), PinPath);
    Resp->SetStringField(TEXT("value"), Value);
    Resp->SetBoolField(TEXT("set"), bSet);
    Resp->SetBoolField(TEXT("pin_found"), bPinFound);
    Resp->SetStringField(TEXT("current_value"), ReadBack);
    // A write that did not land is a failure, and nothing is compiled or saved for it.
    if (!bSet)
    {
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOutcomeReply(Resp, false, bPinFound
            ? FString::Printf(TEXT("set_rigvm_pin_default: the value did not land; the pin still holds '%s'. Nothing was compiled or saved."), *ReadBack)
            : FString::Printf(TEXT("set_rigvm_pin_default: no pin '%s' in the rig's main graph. Nothing was compiled or saved."), *PinPath));
    }

    FString SaveErr;
    const bool bSaved = RigVM_CompileAndSave(CRBP, SaveErr);
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("set_rigvm_pin_default"), SaveErr);
}

// ---------------------------------------------------------------------------
// add_rigvm_link
// ---------------------------------------------------------------------------
// MCP:add_rigvm_link - Link an output pin to an input pin in the main RigVM graph of a Control Rig Blueprint (URigVMController::AddLink with its undo, as the editor links, so a new link is one undo step); a link already into that input pin, into a pin inside it or into the pin it is part of, or out of an execute output pin, is replaced. Pins are NodeName.PinName paths as get_rigvm_graph lists them. A new link is then compiled and saved; a failed link (pins missing, incompatible or already linked) is an error with linked and saved false, the graph is left as it was (links the attempt broke are restored), nothing is compiled or saved, and the package keeps the dirty flag it had; should the graph still differ from before, the error says so and the package stays dirty. Refused during PIE unless force. Add nodes with add_rigvm_node and set unlinked inputs with set_rigvm_pin_default; Blueprint graphs use connect_pins. Inverse: remove_rigvm_link.
//   @retired connect_pins - asset_path=<Control Rig>, source_node_id=<NodeA>, source_pin=<pin path below NodeA>, target_node_id=<NodeB>, target_pin=<pin path below NodeB> (a NodeA.Pin path split at its first dot)
//   @param control_rig_path - Path to the UControlRigBlueprint asset
//   @param source_pin - Output pin path NodeA.PinName
//   @param target_pin - Input pin path NodeB.PinName
//   @returns { asset_path: string, source_pin: string, target_pin: string, linked: bool, link_count: int, saved: bool, save_error: string }
TSharedPtr<FJsonObject> HandleAddRigVMLink(const TSharedPtr<FJsonObject>& Params)
{
    FString RigPath, SourcePin, TargetPin;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("control_rig_path"), RigPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("source_pin"), SourcePin, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_pin"), TargetPin, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    UControlRigBlueprint* CRBP = nullptr;
    URigVMController* Controller = nullptr;
    if (TSharedPtr<FJsonObject> Error = RigVM_LoadController(RigPath, CRBP, Controller))
    {
        return Error;
    }

    // The graph and the package's dirty flag before the call, so that a failed link can leave the package clean.
    UPackage* Package = CRBP->GetOutermost();
    const bool bPackageWasDirty = Package->IsDirty();
    const FString GraphBefore = RigVM_GraphFingerprint(CRBP->GetDefaultModel());

    // With undo set up, AddLink records what it changes (the links it breaks on the target pin, the types it
    // resolves) into its own action, and cancelling that action on every failure past its first change undoes
    // them; without it a link that fails after those steps leaves them in the graph. A new link is one action
    // on the rig's action stack, and so one undo step.
    const bool bLinked = Controller->AddLink(
        SourcePin, TargetPin, /*bSetupUndoRedo*/ true);

    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
    Resp->SetStringField(TEXT("source_pin"), SourcePin);
    Resp->SetStringField(TEXT("target_pin"), TargetPin);
    Resp->SetBoolField(TEXT("linked"), bLinked);
    if (!bLinked)
    {
        // An incompatible, missing or already-linked pairing is the engine returning false here, and the rig is
        // neither compiled nor saved; the payload still says so (saved=false). The cancel of a failure past
        // AddLink's first change puts the graph back but not the dirty flag its changes set, so the flag is put
        // back too, once the graph is measured to be what it was.
        URigVMGraph* Model = CRBP->GetDefaultModel();
        const bool bGraphUnchanged = RigVM_GraphFingerprint(Model).Equals(GraphBefore, ESearchCase::CaseSensitive);
        if (bGraphUnchanged)
        {
            Package->SetDirtyFlag(bPackageWasDirty);
        }
        Resp->SetNumberField(TEXT("link_count"), Model ? Model->GetLinks().Num() : 0);
        Resp->SetBoolField(TEXT("saved"), false);
        const FString Failure = FString::Printf(
            TEXT("AddLink returned false for '%s' -> '%s' (pins incompatible, missing, or already linked)"), *SourcePin, *TargetPin);
        return mcp_common::MakeOutcomeReply(Resp, false, bGraphUnchanged
            ? Failure + TEXT("; the graph was left as it was and the rig was not compiled or saved")
            : Failure + TEXT(", and the graph CHANGED although the link failed: the rig was not compiled or saved and its ")
                TEXT("package stays dirty, so read it with get_rigvm_graph before saving it"));
    }

    FString SaveErr;
    const bool bSaved = RigVM_CompileAndSave(CRBP, SaveErr);

    URigVMGraph* Model = CRBP->GetDefaultModel();
    Resp->SetNumberField(TEXT("link_count"), Model ? Model->GetLinks().Num() : 0);
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("add_rigvm_link"), SaveErr);
}

// MCP:remove_rigvm_link - Break links into an input pin in the main RigVM graph of a Control Rig Blueprint (URigVMController::BreakLink / BreakAllLinks with their undo, one undo step), then compile and save the rig. Inverse of add_rigvm_link: with source_pin only the link from that output pin goes; without it every link into target_pin goes. Pins are NodeName.PinName paths as get_rigvm_graph lists them. A pin that does not exist is an error; a pin with no such link is an honest no-op (removed=false, nothing compiled or saved). The reply re-reads the pin (links_left) and the graph's link_count. Refused during PIE unless force. The whole node: remove_rigvm_node.
//   @retired disconnect_pin - asset_path=<Control Rig>, node_id=<NodeB>, pin_name=<pin path below NodeB>; only the link from NodeA.Pin: add linked_node_id=<NodeA>, linked_pin=<Pin>
//   @param control_rig_path - Path to the UControlRigBlueprint asset
//   @param target_pin - Input pin path NodeB.PinName whose incoming link(s) to break
//   @param source_pin - Optional output pin path NodeA.PinName: only the link from it is broken
//   @returns { asset_path: string, target_pin: string, source_pin?: string, removed: bool, changed?: bool, links_removed: int, links_left: int, link_count: int, saved: bool, save_error: string }
TSharedPtr<FJsonObject> HandleRemoveRigVMLink(const TSharedPtr<FJsonObject>& Params)
{
    FString RigPath, TargetPin, SourcePin;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("control_rig_path"), RigPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_pin"), TargetPin)) { return Missing; }
    Params->TryGetStringField(TEXT("source_pin"), SourcePin);

    UControlRigBlueprint* CRBP = nullptr;
    URigVMController* Controller = nullptr;
    if (TSharedPtr<FJsonObject> Error = RigVM_LoadController(RigPath, CRBP, Controller))
    {
        return Error;
    }
    URigVMGraph* Model = CRBP->GetDefaultModel();
    if (!Model)
    {
        return mcp_common::MakeErrorReply(TEXT("Control rig blueprint has no default RigVM model"));
    }
    URigVMPin* Target = Model->FindPin(TargetPin);
    if (!Target)
    {
        return mcp_common::MakeErrorReply(FString::Printf(TEXT("Pin '%s' not found in the RigVM graph (get_rigvm_graph lists the pin paths); nothing was changed"), *TargetPin));
    }
    URigVMPin* Source = nullptr;
    if (!SourcePin.IsEmpty())
    {
        Source = Model->FindPin(SourcePin);
        if (!Source)
        {
            return mcp_common::MakeErrorReply(FString::Printf(TEXT("Pin '%s' not found in the RigVM graph; nothing was changed"), *SourcePin));
        }
    }

    const TArray<URigVMPin*> SourcesBefore = Target->GetLinkedSourcePins();
    const int32 Matching = Source ? (SourcesBefore.Contains(Source) ? 1 : 0) : SourcesBefore.Num();

    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
    Resp->SetStringField(TEXT("target_pin"), TargetPin);
    if (Source)
    {
        Resp->SetStringField(TEXT("source_pin"), SourcePin);
    }
    if (Matching == 0)
    {
        Resp->SetBoolField(TEXT("removed"), false);
        Resp->SetNumberField(TEXT("links_removed"), 0);
        Resp->SetNumberField(TEXT("links_left"), SourcesBefore.Num());
        Resp->SetNumberField(TEXT("link_count"), Model->GetLinks().Num());
        Resp->SetBoolField(TEXT("saved"), false);
        Resp->SetStringField(TEXT("note"), Source
            ? TEXT("the target pin has no link from that source pin; nothing changed")
            : TEXT("the target pin has no incoming link; nothing changed"));
        return mcp_common::MakeNoChangeReply(Resp,
            TEXT("URigVMPin::GetLinkedSourcePins on the target pin has no matching link"));
    }

    const bool bBroken = Source
        ? Controller->BreakLink(SourcePin, TargetPin, /*bSetupUndoRedo*/ true)
        : Controller->BreakAllLinks(TargetPin, /*bAsInput*/ true, /*bSetupUndoRedo*/ true);

    // The re-read: what still feeds the target pin.
    URigVMPin* TargetAfter = Model->FindPin(TargetPin);
    const TArray<URigVMPin*> SourcesAfter = TargetAfter ? TargetAfter->GetLinkedSourcePins() : TArray<URigVMPin*>();
    const bool bGone = Source ? !SourcesAfter.Contains(Source) : SourcesAfter.Num() == 0;
    if (!bBroken || !bGone)
    {
        Resp->SetBoolField(TEXT("removed"), false);
        Resp->SetNumberField(TEXT("links_left"), SourcesAfter.Num());
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOutcomeReply(Resp, false, FString::Printf(
            TEXT("%s did not break the link(s) into '%s'; the rig was not compiled or saved"),
            Source ? TEXT("BreakLink") : TEXT("BreakAllLinks"), *TargetPin));
    }

    FString SaveErr;
    const bool bSaved = RigVM_CompileAndSave(CRBP, SaveErr);
    URigVMGraph* ModelAfter = CRBP->GetDefaultModel();
    Resp->SetBoolField(TEXT("removed"), bGone);
    Resp->SetNumberField(TEXT("links_removed"), SourcesBefore.Num() - SourcesAfter.Num());
    Resp->SetNumberField(TEXT("links_left"), SourcesAfter.Num());
    Resp->SetNumberField(TEXT("link_count"), ModelAfter ? ModelAfter->GetLinks().Num() : 0);
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("remove_rigvm_link"), SaveErr);
}

// ---------------------------------------------------------------------------
// get_rigvm_graph
// ---------------------------------------------------------------------------
// MCP:get_rigvm_graph - Read the main RigVM graph of a Control Rig Blueprint, loaded by asset path: every node with its name, title, type (the rig-unit struct, or the node class otherwise) and top-level pins, each pin with its name, NodeName.PinName path, direction and is_execute, plus node_count and link_count; each pin also has its default_value (not on execute pins) and linked_to, the node and pin path at the other end of each of its links, and each node its object_path. The sub-pins of struct pins are not expanded. Read-only: nothing is compiled or saved, and no PIE is needed. A path that is not a Control Rig Blueprint, or one with no default RigVM model, is an error. Use the pin paths with add_rigvm_link and set_rigvm_pin_default; add nodes with add_rigvm_node, take one out with remove_rigvm_node; the bones and controls of the rig: get_rig_hierarchy.
//   @retired get_graph_nodes - asset_path=<Control Rig>; the same nodes, each with node_id (its name), and each pin with default_value and linked_to
//   @param control_rig_path - Asset path of the UControlRigBlueprint, e.g. "/Game/Rigs/CR_Mannequin".
//   @returns { asset_path: string, nodes: [{ name: string, object_path: string, title: string, type: string, pin_count: int, pins: [{ name: string, path: string, direction: string, is_execute: bool, default_value?: string, linked_to: [{ node_id: string, pin_name: string }] }] }], node_count: int, link_count: int }
TSharedPtr<FJsonObject> HandleGetRigVMGraph(const TSharedPtr<FJsonObject>& Params)
{
    FString RigPath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("control_rig_path"), RigPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    UControlRigBlueprint* CRBP = nullptr;
    if (TSharedPtr<FJsonObject> Error = RigVM_LoadBlueprint(RigPath, CRBP))
    {
        return Error;
    }

    URigVMGraph* Model = CRBP->GetDefaultModel();
    if (!Model)
        return mcp_common::MakeErrorReply(TEXT("Control rig blueprint has no default RigVM model"));

    TArray<TSharedPtr<FJsonValue>> Nodes;
    for (URigVMNode* Node : Model->GetNodes())
    {
        if (Node)
        {
            Nodes.Add(MakeShared<FJsonValueObject>(NodeToJson(Node)));
        }
    }

    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
    Resp->SetArrayField(TEXT("nodes"), Nodes);
    Resp->SetNumberField(TEXT("node_count"), Model->GetNodes().Num());
    Resp->SetNumberField(TEXT("link_count"), Model->GetLinks().Num());
    return mcp_common::MakeOkReply(Resp);
}

// ---------------------------------------------------------------------------
// remove_rigvm_node
// ---------------------------------------------------------------------------
// MCP:remove_rigvm_node - Remove a node from a Control Rig's RigVM solver graph, then compile and save the rig. A node that is not found, or that the controller fails to remove, is an error and nothing is compiled or saved.
//   @retired remove_graph_node - asset_path=<Control Rig>, node_id=<node_name>
//   @param control_rig_path - Path to the UControlRigBlueprint asset
//   @param node_name - Graph node name to remove, as reported by add_rigvm_node
//   @returns { asset_path: string, node_name: string, removed: bool, node_count: int, saved: bool, save_error: string }
TSharedPtr<FJsonObject> HandleRemoveRigVMNode(const TSharedPtr<FJsonObject>& Params)
{
    FString RigPath, NodeName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("control_rig_path"), RigPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("node_name"), NodeName, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    UControlRigBlueprint* CRBP = nullptr;
    URigVMController* Controller = nullptr;
    if (TSharedPtr<FJsonObject> Error = RigVM_LoadController(RigPath, CRBP, Controller))
    {
        return Error;
    }

    URigVMGraph* Model = CRBP->GetDefaultModel();
    if (!Model)
        return mcp_common::MakeErrorReply(TEXT("Control rig blueprint has no default RigVM model"));

    URigVMNode* Node = Model->FindNodeByName(FName(*NodeName));
    if (!Node)
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Node '%s' not found in RigVM graph"), *NodeName));

    const bool bRemoved = Controller->RemoveNode(Node, /*bSetupUndoRedo*/ false, /*bPrintPythonCommand*/ false);

    TSharedPtr<FJsonObject> Resp = RigVM_StartReply(CRBP);
    Resp->SetStringField(TEXT("node_name"), NodeName);
    Resp->SetBoolField(TEXT("removed"), bRemoved);
    if (!bRemoved)
    {
        // Nothing was removed, so the rig is neither compiled nor saved; the payload still says so.
        Resp->SetNumberField(TEXT("node_count"), Model->GetNodes().Num());
        Resp->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeOutcomeReply(Resp, false, FString::Printf(
            TEXT("RemoveNode returned false for '%s'; the rig was not compiled or saved"), *NodeName));
    }

    FString SaveErr;
    const bool bSaved = RigVM_CompileAndSave(CRBP, SaveErr);
    Resp->SetNumberField(TEXT("node_count"), Model->GetNodes().Num());
    return mcp_common::MakeSavedReply(Resp, bSaved, TEXT("remove_rigvm_node"), SaveErr);
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("add_rigvm_link"), &HandleAddRigVMLink },
    { TEXT("add_rigvm_node"), &HandleAddRigVMNode },
    { TEXT("get_rigvm_graph"), &HandleGetRigVMGraph },
    { TEXT("remove_rigvm_link"), &HandleRemoveRigVMLink },
    { TEXT("remove_rigvm_node"), &HandleRemoveRigVMNode },
    { TEXT("set_rigvm_pin_default"), &HandleSetRigVMPinDefault },
};
} // namespace UEAgentRigVMCommands
