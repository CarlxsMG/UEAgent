// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"

// UnrealUSDWrapper headless USD API (UE::FUsdStage / FUsdPrim / FSdfLayer /
// FSdfReference / FSdfPayload / FUsdReferences / FUsdPayloads). All
// UNREALUSDWRAPPER_API.
#include "UnrealUSDWrapper.h"
#include "Commands/USD/UEAgentUsdRegistry.h"  // stage registry + helpers shared by the USD handlers
#include "UsdWrappers/UsdStage.h"
#include "UsdWrappers/UsdPrim.h"
#include "UsdWrappers/SdfLayer.h"
#include "UsdWrappers/SdfPath.h"
#include "UsdWrappers/UsdReferences.h"
#include "UsdWrappers/UsdPayloads.h"
#include "UsdWrappers/ForwardDeclarations.h"

/**
 * USD layer-composition commands.
 *
 * Reads and mutates the USD composition graph: layer-stack enumeration, sub-layer
 * insert/remove, references (external/internal), payloads, muting, and the
 * current edit target. Backed by the UnrealUSDWrapper headless API (no UObject,
 * no World, no PIE).
 *
 * Engine APIs (module UnrealUSDWrapper, Public/UsdWrappers/):
 *   - UE::FUsdStage::GetLayerStack(bool) / SetEditTarget(Layer) / MuteAndUnmuteLayers (UsdStage.h)
 *   - UE::FSdfLayer::GetSubLayerPaths / InsertSubLayerPath / RemoveSubLayerPath / Save /
 *     IsDirty / GetIdentifier / GetRealPath / IsMuted (SdfLayer.h)
 *   - UE::FSdfReference (struct: AssetPath + PrimPath + LayerOffset; SdfLayer.h)
 *   - UE::FUsdReferences::AddReference / AddInternalReference / ClearReferences (UsdReferences.h)
 *   - UE::FUsdPayloads::AddPayload (UsdPayloads.h)
 *   - UE::FUsdPrim::GetReferences / GetPayloads (UsdPrim.h)
 *
 * Modules: UnrealUSDWrapper, USDUtilities (Runtime; USD error capture via UEAgentUsdRegistry.h).
 * Plugin:  USDCore (EnabledByDefault:false; UEAgent.uplugin enables it).
 */
namespace UEAgentUsdLayerCommands
{

// MCP-DOMAIN: USD

namespace
{
	// Read a JSON string-array field from Params. Missing / non-array -> empty
	// TArray (NOT an error — handlers decide whether absence is meaningful).
	TArray<FString> UsdLayer_ReadStringArray(const TSharedPtr<FJsonObject>& Params, const TCHAR* FieldName)
	{
		TArray<FString> Out;
		if (!Params.IsValid()) { return Out; }
		const TArray<TSharedPtr<FJsonValue>>* ArrPtr = nullptr;
		if (!Params->TryGetArrayField(FieldName, ArrPtr) || !ArrPtr) { return Out; }
		Out.Reserve(ArrPtr->Num());
		for (const TSharedPtr<FJsonValue>& V : *ArrPtr)
		{
			if (!V.IsValid()) { continue; }
			FString S;
			if (V->TryGetString(S) && !S.IsEmpty())
			{
				Out.Add(S);
			}
		}
		return Out;
	}

	// The stage registered as StageName (valid or not), or an empty stage when the registry has no such entry.
	UE::FUsdStage UsdLayer_FindStage(const FString& StageName)
	{
		if (UE::FUsdStage* Found = UEAgent::UsdRegistry::GStageNameCache.Find(StageName))
		{
			return *Found;
		}
		return UE::FUsdStage();
	}

	// The prim at PrimPath on the stage registered as StageName; invalid when either does not resolve.
	UE::FUsdPrim UsdLayer_FindPrim(const FString& StageName, const FString& PrimPath)
	{
		UE::FUsdStage Stage = UsdLayer_FindStage(StageName);
		if (!Stage)
		{
			return UE::FUsdPrim();
		}
		return Stage.GetPrimAtPath(UE::FSdfPath(*PrimPath));
	}

	// The layer stack as list_usd_stage_layers lists it and set_usd_edit_target indexes it -- one enumeration, so
	// an index read from the one is the index the other takes: GetLayerStack(true), which puts the session layer
	// and its sublayers first and the root layer and its sublayers after them (every stage the USD wrapper opens or
	// creates has an anonymous session layer, so the root layer is not at 0).
	struct FUsdLayerStackView
	{
		TArray<UE::FSdfLayer> Layers;
		int32 SessionCount = 0;               // the leading entries, which are session layers
		int32 RootIndex = INDEX_NONE;         // the stage's root layer
		int32 EditTargetIndex = INDEX_NONE;   // the layer the stage's edit target writes to, when it is in the stack
	};

	FUsdLayerStackView UsdLayer_StackView(const UE::FUsdStage& Stage)
	{
		FUsdLayerStackView View;
		View.Layers = Stage.GetLayerStack(/*bIncludeSessionLayers=*/true);
		// GetLayerStack(false) is the same list without the session part, which comes first.
		const int32 PersistentCount = Stage.GetLayerStack(/*bIncludeSessionLayers=*/false).Num();
		View.SessionCount = FMath::Clamp(View.Layers.Num() - PersistentCount, 0, View.Layers.Num());

		const UE::FSdfLayer RootLayer = Stage.GetRootLayer();
		const FString RootId = RootLayer ? RootLayer.GetIdentifier() : FString();
		const UE::FSdfLayer EditTarget = Stage.GetEditTarget();
		const FString EditTargetId = EditTarget ? EditTarget.GetIdentifier() : FString();
		for (int32 Index = 0; Index < View.Layers.Num(); ++Index)
		{
			if (!View.Layers[Index])
			{
				continue;
			}
			const FString Id = View.Layers[Index].GetIdentifier();
			if (View.RootIndex == INDEX_NONE && Index >= View.SessionCount && !RootId.IsEmpty() && Id.Equals(RootId, ESearchCase::CaseSensitive))
			{
				View.RootIndex = Index;
			}
			if (View.EditTargetIndex == INDEX_NONE && !EditTargetId.IsEmpty() && Id.Equals(EditTargetId, ESearchCase::CaseSensitive))
			{
				View.EditTargetIndex = Index;
			}
		}
		return View;
	}

	// stage_name and prim_path of the prim-editing commands, both required and non-empty: the error
	// reply for the first one missing, or null.
	TSharedPtr<FJsonObject> UsdLayer_ReadStageAndPrim(const TSharedPtr<FJsonObject>& Params, FString& OutStageName, FString& OutPrimPath)
	{
		if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("stage_name"), OutStageName)) { return Missing; }
		if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("prim_path"), OutPrimPath)) { return Missing; }
		return nullptr;
	}

	// The target prim of a reference or payload arc: the given path, or an empty SdfPath -- the target layer's
	// defaultPrim -- when none is given.
	UE::FSdfPath UsdLayer_ArcTargetPath(const FString& PrimPathForTarget)
	{
		return PrimPathForTarget.IsEmpty() ? UE::FSdfPath() : UE::FSdfPath(*PrimPathForTarget);
	}

	// What add_usd_reference and add_usd_payload read: stage, prim and asset (required), then the
	// optional target prim and list position.
	struct FUsdLayerArcRequest
	{
		FString StageName;
		FString PrimPath;
		FString AssetPath;
		FString PrimPathForTarget;
		FString PositionStr;

		// The reply both commands open with: stage, prim, asset and list position (BackOfPrependList when
		// none is given).
		TSharedPtr<FJsonObject> NewResult() const
		{
			TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
			Result->SetStringField(TEXT("stage_name"), StageName);
			Result->SetStringField(TEXT("prim_path"), PrimPath);
			Result->SetStringField(TEXT("asset_path"), AssetPath);
			Result->SetStringField(TEXT("position"), PositionStr.IsEmpty() ? TEXT("BackOfPrependList") : PositionStr);
			Result->SetStringField(TEXT("prim_path_for_target"), PrimPathForTarget);
			Result->SetBoolField(TEXT("uses_default_prim"), PrimPathForTarget.IsEmpty());
			return Result;
		}

		// The prim of the target layer to import: prim_path_for_target, or an EMPTY path when it is empty, which
		// USD reads as "the target layer's defaultPrim". The absolute root '/' is not a prim path, and USD's
		// reference and payload validation refuse it.
		UE::FSdfPath TargetPath() const
		{
			return UsdLayer_ArcTargetPath(PrimPathForTarget);
		}
	};

	// Fills Out from Params: the error reply for the first required field missing, or null.
	TSharedPtr<FJsonObject> UsdLayer_ReadArcRequest(const TSharedPtr<FJsonObject>& Params, FUsdLayerArcRequest& Out)
	{
		if (TSharedPtr<FJsonObject> Missing = UsdLayer_ReadStageAndPrim(Params, Out.StageName, Out.PrimPath))
		{
			return Missing;
		}
		if (!Params->TryGetStringField(TEXT("asset_path"), Out.AssetPath) || Out.AssetPath.IsEmpty())
		{
			return mcp_common::MakeErrorReply(TEXT("Missing required 'asset_path' parameter"));
		}
		Params->TryGetStringField(TEXT("prim_path_for_target"), Out.PrimPathForTarget);
		Params->TryGetStringField(TEXT("position"), Out.PositionStr);
		return nullptr;
	}

	// After a prim edit that changed nothing (bChanged false) and raised no USD error: when the stage StageName,
	// or the prim at PrimPath in it, does not resolve, Result is marked failed with the reason and returned; else
	// null. It tells "stage/prim not found" apart from "the wrapper returned false".
	TSharedPtr<FJsonObject> UsdLayer_PrimEditFailure(bool bChanged, const FString& StageName, const FString& PrimPath,
		const TSharedPtr<FJsonObject>& Result)
	{
		if (bChanged || Result->HasField(TEXT("errors")))
		{
			return nullptr;
		}
		const UE::FUsdStage Stage = UsdLayer_FindStage(StageName);
		if (!Stage)
		{
			return UEAgent::UsdCommon::FailReply(Result, FString::Printf(TEXT("Stage '%s' could not be resolved"), *StageName));
		}
		if (!Stage.GetPrimAtPath(UE::FSdfPath(*PrimPath)))
		{
			return UEAgent::UsdCommon::FailReply(Result, FString::Printf(TEXT("Prim '%s' not found in stage '%s'"), *PrimPath, *StageName));
		}
		return nullptr;
	}

	// The outcome of an add_* arc edit, written into Result: added is the wrapper's answer, has_arcs the prim re-read
	// afterwards (it lists authored arcs of that kind). Returns the error for a call where not both hold, else empty.
	FString UsdLayer_ArcAddedOutcome(const TCHAR* Command, const TCHAR* ArcKind, bool bAdded, bool bHasArcs,
		const TSharedPtr<FJsonObject>& Result)
	{
		Result->SetBoolField(TEXT("added"), bAdded);
		Result->SetBoolField(TEXT("has_arcs"), bHasArcs);
		if (bAdded && bHasArcs)
		{
			return FString();
		}
		return bAdded
			? FString::Printf(TEXT("%s: the wrapper reported the %s added, but the prim lists no authored %s"), Command, ArcKind, ArcKind)
			: FString::Printf(TEXT("%s: USD rejected the %s (its messages are in errors)"), Command, ArcKind);
	}
}

// ---------------------------------------------------------------------------
// list_usd_stage_layers
// ---------------------------------------------------------------------------
// MCP:list_usd_stage_layers - List the layer stack of a USD stage opened with open_usd_stage or create_usd_stage, read-only: each layer's index, identifier, real_path, is_root, is_session, is_edit_target, is_muted, dirty and sublayer paths, plus root_layer_index, session_layer_count, edit_target_index, count and any captured USD errors; with layer_index only that layer. The indices are the ones set_usd_edit_target takes: the full stack, the stage's session layer and its sublayers first (every stage these tools open or create has an anonymous session layer), then the root layer and its sublayers, so the root is usually index 1. An unregistered stage_name, a layer_index outside the stack or an invalid layer at it is an error.
//   @param stage_name [string!] - Name the stage was registered under via open_usd_stage or create_usd_stage.
//   @param include_session_layers [bool] - When true (default) the session layers are listed too; false leaves them out of layers without renumbering the rest, so the root keeps its index. layer_index ignores it.
//   @param layer_index - Optional 0-based index into the full stack, as set_usd_edit_target counts it (root_layer_index gives the root); report only that layer
//   @returns { stage_name: string, include_session_layers: bool, root_layer_index: int, session_layer_count: int, edit_target_index: int (-1 when the edit target is outside the stack), count: int, layers: [{ index: int, identifier: string, real_path: string, is_root: bool, is_session: bool, is_edit_target: bool, is_muted: bool, dirty: bool, sub_layer_paths: [string], sub_layer_count: int }], layer_index?: int, errors: [string]? }

TSharedPtr<FJsonObject> HandleListUsdStageLayers(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("stage_name"), StageName)) { return Missing; }

	bool bIncludeSession = true;
	Params->TryGetBoolField(TEXT("include_session_layers"), bIncludeSession);
	int32 OnlyIndex = INDEX_NONE;
	const bool bIndexIsNumber = Params->TryGetNumberField(TEXT("layer_index"), OnlyIndex);
	const bool bOneLayer = Params->HasField(TEXT("layer_index"));
	if (bOneLayer && !bIndexIsNumber)
	{
		return mcp_common::MakeErrorReply(TEXT("layer_index must be an integer"));
	}

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetBoolField(TEXT("include_session_layers"), bIncludeSession);

	// One enumeration for every index this tool reports and set_usd_edit_target takes: the full stack, session
	// layers included. include_session_layers only decides whether the session entries are listed.
	FUsdLayerStackView View;
	bool bStageFound = false;
	UEAgent::UsdCommon::CaptureUsdErrors(
		[&View, &bStageFound, &StageName]()
		{
			if (UE::FUsdStage Stage = UsdLayer_FindStage(StageName))
			{
				View = UsdLayer_StackView(Stage);
				bStageFound = true;
			}
		},
		Result);

	if (!bStageFound)
	{
		return UEAgent::UsdCommon::FailReply(Result,
			FString::Printf(TEXT("Stage '%s' could not be resolved (not in GStageNameCache)"), *StageName));
	}

	const TArray<UE::FSdfLayer>& Stack = View.Layers;
	if (bOneLayer)
	{
		Result->SetNumberField(TEXT("layer_index"), OnlyIndex);
		if (OnlyIndex < 0 || OnlyIndex >= Stack.Num())
		{
			return UEAgent::UsdCommon::FailReply(Result,
				FString::Printf(TEXT("layer_index %d out of range [0, %d)"), OnlyIndex, Stack.Num()));
		}
		if (!Stack[OnlyIndex])
		{
			return UEAgent::UsdCommon::FailReply(Result, FString::Printf(TEXT("layer at index %d is invalid"), OnlyIndex));
		}
	}

	Result->SetNumberField(TEXT("root_layer_index"), View.RootIndex);
	Result->SetNumberField(TEXT("session_layer_count"), View.SessionCount);
	Result->SetNumberField(TEXT("edit_target_index"), View.EditTargetIndex);

	// index is the position in the full stack, so an invalid layer, or a session layer left out, leaves a gap.
	TArray<TSharedPtr<FJsonValue>> LayerArr;
	for (int32 Index = 0; Index < Stack.Num(); ++Index)
	{
		const UE::FSdfLayer& Layer = Stack[Index];
		const bool bSession = Index < View.SessionCount;
		if (!Layer || (bOneLayer && Index != OnlyIndex) || (!bOneLayer && bSession && !bIncludeSession)) { continue; }

		TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetNumberField(TEXT("index"), Index);
		Entry->SetStringField(TEXT("identifier"), Layer.GetIdentifier());
		Entry->SetStringField(TEXT("real_path"),  Layer.GetRealPath());
		Entry->SetBoolField(TEXT("is_root"),     Index == View.RootIndex);
		Entry->SetBoolField(TEXT("is_session"),  bSession);
		Entry->SetBoolField(TEXT("is_edit_target"), Index == View.EditTargetIndex);
		Entry->SetBoolField(TEXT("is_muted"),    Layer.IsMuted());
		Entry->SetBoolField(TEXT("dirty"),       Layer.IsDirty());
		const TArray<TSharedPtr<FJsonValue>> SubArr = mcp_common::StringsToJson(Layer.GetSubLayerPaths());
		Entry->SetArrayField(TEXT("sub_layer_paths"), SubArr);
		Entry->SetNumberField(TEXT("sub_layer_count"), SubArr.Num());
		LayerArr.Add(MakeShared<FJsonValueObject>(Entry));
	}

	Result->SetArrayField(TEXT("layers"), LayerArr);
	Result->SetNumberField(TEXT("count"), LayerArr.Num());
	return mcp_common::MakeOkReply(Result);
}

// ---------------------------------------------------------------------------
// insert_usd_sublayer
// ---------------------------------------------------------------------------
// MCP:insert_usd_sublayer - Add a sublayer path to the root layer of a registered USD stage, so that layer's opinions compose into the stage, then save the root layer to disk (Save without force: the whole root layer, including any other unsaved edits on it). Read the stack and its indices with list_usd_stage_layers, take a sublayer out by index with remove_usd_sublayer, and to author into the new layer point set_usd_edit_target at it. The path is not checked to exist; USD complaints come back in errors. No undo step. inserted is read back from the root layer's list. A path already in the list is a success that changes nothing (already_present=true, saved=false). On an in-memory stage (anonymous root layer, in_memory=true) the insert is a success with saved=false, since there is no file to save to. On a file-backed stage success requires the save: a failed save answers success=false with saved=false. Idempotent in effect: a repeat adds nothing. An unregistered stage_name is an error.
//   @param stage_name [string!] - Exact name the stage was registered under by create_usd_stage or open_usd_stage (a stage only in the USD cache is not found here).
//   @param sublayer_path [string!] - Path or USD identifier of the layer to insert, e.g. "D:/USD/props.usda" or "./props.usda" (resolved relative to the root layer); compared with the existing entries as text, case ignored.
//   @param index [integer] - 0-based position in the root layer's sublayer list, where 0 is the strongest; -1 (default) appends as the weakest. The reply's index echoes this value, not the resulting position.
//   @returns { stage_name: string, sublayer_path: string, index: int, inserted: bool, already_present: bool, in_memory: bool, new_count: int, saved: bool, note?: string, errors: [string]? }

TSharedPtr<FJsonObject> HandleInsertUsdSublayer(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("stage_name"), StageName)) { return Missing; }

	FString SublayerPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("sublayer_path"), SublayerPath)) { return Missing; }

	int32 Index = -1;
	Params->TryGetNumberField(TEXT("index"), Index);

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetStringField(TEXT("sublayer_path"), SublayerPath);
	Result->SetNumberField(TEXT("index"), Index);

	bool bRootFound = false;
	bool bInserted = false;
	bool bAlreadyPresent = false;
	bool bInMemory = false;
	int32 NewCount = 0;
	bool bSaved = false;

	UEAgent::UsdCommon::CaptureUsdErrors(
		[&StageName, &SublayerPath, Index, &bRootFound, &bInserted, &bAlreadyPresent, &bInMemory, &NewCount, &bSaved]()
		{
			UE::FUsdStage Stage = UsdLayer_FindStage(StageName);
			if (!Stage) { return; }

			UE::FSdfLayer Root = Stage.GetRootLayer();
			if (!Root) { return; }
			bRootFound = true;
			// An anonymous root layer (a stage created without a file) has no file to save to: the edit lives in
			// memory with the stage, which is all such a stage ever has.
			bInMemory = Root.IsAnonymous();

			const TArray<FString> Current = Root.GetSubLayerPaths();
			if (Current.Contains(SublayerPath))
			{
				// Idempotent: the path is already there — no mutation, no save.
				bAlreadyPresent = true;
				NewCount = Current.Num();
				return;
			}

			Root.InsertSubLayerPath(SublayerPath, Index);
			// Read back: inserted means the root layer's list grew (USD may store the path in another spelling).
			const TArray<FString> After = Root.GetSubLayerPaths();
			bInserted = After.Num() > Current.Num() || After.Contains(SublayerPath);
			NewCount = After.Num();
			if (bInserted && !bInMemory)
			{
				bSaved = Root.Save(/*bForce*/ false);
			}
		},
		Result);

	if (!bRootFound)
	{
		// Stage resolved to nothing — flag honestly rather than returning
		// success with empty values.
		return UEAgent::UsdCommon::FailReply(Result,
			FString::Printf(TEXT("Stage '%s' could not be resolved or root layer invalid"), *StageName));
	}

	Result->SetBoolField(TEXT("inserted"), bInserted);
	Result->SetBoolField(TEXT("already_present"), bAlreadyPresent);
	Result->SetBoolField(TEXT("in_memory"), bInMemory);
	Result->SetNumberField(TEXT("new_count"), NewCount);
	if (bAlreadyPresent)
	{
		// Nothing to do: the list already has the path, so nothing changed and nothing needed saving.
		Result->SetBoolField(TEXT("saved"), false);
		Result->SetStringField(TEXT("note"), TEXT("The sublayer path is already in the root layer's list; nothing changed, nothing saved."));
		return mcp_common::MakeNoChangeReply(Result, TEXT("FSdfLayer::GetSubLayerPaths of the root layer contains the path"));
	}
	if (!bInserted)
	{
		return UEAgent::UsdCommon::FailReply(Result, FString::Printf(
			TEXT("insert_usd_sublayer: the root layer's sublayer list did not take '%s' (see errors); nothing was saved."), *SublayerPath));
	}
	if (bInMemory)
	{
		// An in-memory stage cannot be saved, and has nothing on disk to fall out of step with.
		Result->SetBoolField(TEXT("saved"), false);
		Result->SetStringField(TEXT("note"), TEXT("In-memory stage (anonymous root layer): the sublayer is inserted in memory; there is no file to save it to."));
		return mcp_common::MakeOutcomeReply(Result, bInserted);
	}
	return mcp_common::MakeSavedReply(Result, bSaved, TEXT("insert_usd_sublayer"));
}

// ---------------------------------------------------------------------------
// remove_usd_sublayer
// ---------------------------------------------------------------------------
// MCP:remove_usd_sublayer - Remove a sublayer by index from the stage's root layer's composition stack, in memory (save_usd_stage writes it). removed is read back: the root layer's sublayer list must have lost that entry (one entry fewer, and one removed_path entry fewer), else success is false. An unregistered stage_name or an index outside the list is an error.
//   @param stage_name [string!] - Name the stage was registered under.
//   @param sublayer_index [integer!] - 0-based index into GetSubLayerPaths() of the root layer.
//   @returns { stage_name: string, sublayer_index: int, removed: bool, removed_path: string, new_count: int, errors: [string]? }

TSharedPtr<FJsonObject> HandleRemoveUsdSublayer(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("stage_name"), StageName)) { return Missing; }

	int32 SublayerIndex = 0;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredNumber(Params, TEXT("sublayer_index"), SublayerIndex)) { return Missing; }

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetNumberField(TEXT("sublayer_index"), SublayerIndex);

	bool bAttempted = false;
	bool bRemoved = false;
	int32 NewCount = 0;
	FString RemovedPath;

	UEAgent::UsdCommon::CaptureUsdErrors(
		[&StageName, SublayerIndex, &bAttempted, &bRemoved, &NewCount, &RemovedPath]()
		{
			UE::FUsdStage Stage = UsdLayer_FindStage(StageName);
			if (!Stage) { return; }

			UE::FSdfLayer Root = Stage.GetRootLayer();
			if (!Root) { return; }

			const TArray<FString> Current = Root.GetSubLayerPaths();
			if (SublayerIndex < 0 || SublayerIndex >= Current.Num())
			{
				return; // surfaced via the post-call branch below
			}

			RemovedPath = Current[SublayerIndex];
			Root.RemoveSubLayerPath(SublayerIndex);
			bAttempted = true;
			// Read back: the list lost exactly one entry, and it was an entry with the removed path.
			const TArray<FString> After = Root.GetSubLayerPaths();
			NewCount = After.Num();
			const auto CountOf = [&RemovedPath](const TArray<FString>& Paths)
			{
				int32 Count = 0;
				for (const FString& Path : Paths)
				{
					Count += Path == RemovedPath ? 1 : 0;
				}
				return Count;
			};
			bRemoved = After.Num() == Current.Num() - 1 && CountOf(After) == CountOf(Current) - 1;
		},
		Result);

	if (!bAttempted)
	{
		// Best-effort: report whether the stage was unresolved vs the index was OOR.
		return UEAgent::UsdCommon::FailReply(Result, !UsdLayer_FindStage(StageName)
			? FString::Printf(TEXT("Stage '%s' could not be resolved"), *StageName)
			: FString::Printf(TEXT("sublayer_index %d out of range"), SublayerIndex));
	}

	Result->SetBoolField(TEXT("removed"), bRemoved);
	Result->SetStringField(TEXT("removed_path"), RemovedPath);
	Result->SetNumberField(TEXT("new_count"), NewCount);
	return mcp_common::MakeOutcomeReply(Result, bRemoved, bRemoved ? FString() : FString::Printf(
		TEXT("remove_usd_sublayer: after removing '%s' at index %d the root layer still lists it (%d entries; see errors)."),
		*RemovedPath, SublayerIndex, NewCount));
}

// ---------------------------------------------------------------------------
// add_usd_reference
// ---------------------------------------------------------------------------
// MCP:add_usd_reference - Add an external reference arc to a prim of a registered USD stage, so prim_path composes the prim prim_path_for_target of the layer file at asset_path, or that layer's defaultPrim when prim_path_for_target is empty (uses_default_prim). For a prim of the same stage use add_usd_internal_reference, for a load-on-demand arc add_usd_payload; clear_usd_references is the inverse, and get_usd_prim_info or list_usd_prims shows the composed result. The arc is authored on the stage's current edit target layer (set_usd_edit_target; list_usd_stage_layers shows the stack) and stays in memory until save_usd_stage. No undo step. The call fails when USD rejects the arc (added=false, its messages in errors) or the prim then lists no authored references (has_arcs=false); an unregistered stage_name or a prim that does not exist is an error (success=false) and nothing is authored.
//   @param stage_name [string!] - Name the stage was registered under by open_usd_stage or create_usd_stage (list_usd_stages shows it), e.g. "Shot010".
//   @param prim_path [string!] - Absolute SdfPath of the existing prim that receives the reference, e.g. "/World/Chair"; define_usd_prim creates one.
//   @param asset_path [string!] - Identifier of the layer to reference: an absolute file path such as "C:/Assets/chair.usda", or a path relative to the layer being edited such as "./chair.usda".
//   @param prim_path_for_target [string] - Absolute path of the prim inside the referenced layer to compose, e.g. "/Chair". Empty (default) authors an empty target path, which USD resolves to the referenced layer's defaultPrim; a layer without one composes nothing there.
//   @param position [string] - "FrontOfPrependList" | "BackOfPrependList" | "FrontOfAppendList" | "BackOfAppendList", case-insensitive; prepended arcs are stronger than appended ones. Default BackOfPrependList, which is also what any other string means (the reply then echoes the string sent).
//   @returns { stage_name: string, prim_path: string, asset_path: string, prim_path_for_target: string, uses_default_prim: bool, added: bool, has_arcs: bool, position: string, errors: [string]? }

TSharedPtr<FJsonObject> HandleAddUsdReference(const TSharedPtr<FJsonObject>& Params)
{
	FUsdLayerArcRequest Request;
	if (TSharedPtr<FJsonObject> Missing = UsdLayer_ReadArcRequest(Params, Request))
	{
		return Missing;
	}
	const EUsdListPosition Pos = UEAgent::UsdCommon::ParseListPosition(Request.PositionStr);

	TSharedPtr<FJsonObject> Result = Request.NewResult();

	bool bAdded = false;

	UEAgent::UsdCommon::CaptureUsdErrors(
		[&Request, Pos, &bAdded]()
		{
			UE::FUsdPrim Prim = UsdLayer_FindPrim(Request.StageName, Request.PrimPath);
			if (!Prim) { return; }

			const UE::FSdfReference Ref(Request.AssetPath, Request.TargetPath());
			bAdded = Prim.GetReferences().AddReference(Ref, Pos);
		},
		Result);

	if (TSharedPtr<FJsonObject> Failure = UsdLayer_PrimEditFailure(bAdded, Request.StageName, Request.PrimPath, Result))
	{
		return Failure;
	}

	const UE::FUsdPrim ReadPrim = UsdLayer_FindPrim(Request.StageName, Request.PrimPath);
	const FString ArcError = UsdLayer_ArcAddedOutcome(TEXT("add_usd_reference"), TEXT("references"), bAdded,
		ReadPrim && ReadPrim.HasAuthoredReferences(), Result);
	return mcp_common::MakeOutcomeReply(Result, ArcError.IsEmpty(), ArcError);
}

// ---------------------------------------------------------------------------
// add_usd_internal_reference
// ---------------------------------------------------------------------------
// MCP:add_usd_internal_reference - Add an internal reference composition arc (references another prim inside the SAME stage; no asset_path needed). The call fails when USD rejects the arc (added=false, its messages in errors) or the prim then lists no authored references (has_arcs=false).
//   @param stage_name [string!] - Name the stage was registered under.
//   @param prim_path [string!] - Prim that owns the reference (the consumer).
//   @param target_prim_path [string!] - Prim inside the same stage to reference.
//   @param position [string] - List position (same vocabulary as add_usd_reference). Default "BackOfPrependList".
//   @returns { stage_name: string, prim_path: string, target_prim_path: string, added: bool, has_arcs: bool, position: string, errors: [string]? }

TSharedPtr<FJsonObject> HandleAddUsdInternalReference(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	FString PrimPath;
	if (TSharedPtr<FJsonObject> Missing = UsdLayer_ReadStageAndPrim(Params, StageName, PrimPath))
	{
		return Missing;
	}

	FString TargetPrimPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_prim_path"), TargetPrimPath)) { return Missing; }

	FString PositionStr;
	Params->TryGetStringField(TEXT("position"), PositionStr);
	const EUsdListPosition Pos = UEAgent::UsdCommon::ParseListPosition(PositionStr);

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetStringField(TEXT("prim_path"), PrimPath);
	Result->SetStringField(TEXT("target_prim_path"), TargetPrimPath);
	Result->SetStringField(TEXT("position"), PositionStr.IsEmpty() ? TEXT("BackOfPrependList") : PositionStr);

	bool bAdded = false;

	UEAgent::UsdCommon::CaptureUsdErrors(
		[&StageName, &PrimPath, &TargetPrimPath, Pos, &bAdded]()
		{
			UE::FUsdPrim Prim = UsdLayer_FindPrim(StageName, PrimPath);
			if (!Prim) { return; }

			// AddInternalReference takes the target SdfPath; LayerOffset
			// defaults to (offset=0, scale=1) so we omit it.
			bAdded = Prim.GetReferences().AddInternalReference(
				UE::FSdfPath(*TargetPrimPath),
				{},
				Pos);
		},
		Result);

	if (TSharedPtr<FJsonObject> Failure = UsdLayer_PrimEditFailure(bAdded, StageName, PrimPath, Result))
	{
		return Failure;
	}

	const UE::FUsdPrim ReadPrim = UsdLayer_FindPrim(StageName, PrimPath);
	const FString ArcError = UsdLayer_ArcAddedOutcome(TEXT("add_usd_internal_reference"), TEXT("references"), bAdded,
		ReadPrim && ReadPrim.HasAuthoredReferences(), Result);
	return mcp_common::MakeOutcomeReply(Result, ArcError.IsEmpty(), ArcError);
}

// ---------------------------------------------------------------------------
// clear_usd_references
// ---------------------------------------------------------------------------
// MCP:clear_usd_references - Remove every reference arc of a prim of a registered USD stage, external and internal alike (UsdReferences::ClearReferences); payloads stay (clear_usd_payloads removes those). The inverse of add_usd_reference and add_usd_internal_reference; no tool removes a single reference. Only the edits on the stage's current edit target layer go, so references authored on other layers still compose (switch layers with set_usd_edit_target; list_usd_stage_layers shows the stack); check the result with get_usd_prim_info. Irreversible: no undo step. The change stays in memory until save_usd_stage. A repeat call leaves the list empty again. An unregistered stage_name or a prim that does not exist is an error (success=false); USD complaints come back in errors. cleared=false fails the call; has_references is the prim re-read, true while another layer still authors references.
//   @param stage_name [string!] - Name the stage was registered under by open_usd_stage or create_usd_stage (list_usd_stages shows it), e.g. "Shot010".
//   @param prim_path [string!] - Absolute SdfPath of the existing prim whose references are cleared, e.g. "/World/Chair"; list_usd_prims lists prim paths.
//   @returns { stage_name: string, prim_path: string, cleared: bool, has_references: bool, errors: [string]? }

TSharedPtr<FJsonObject> HandleClearUsdReferences(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	FString PrimPath;
	if (TSharedPtr<FJsonObject> Missing = UsdLayer_ReadStageAndPrim(Params, StageName, PrimPath))
	{
		return Missing;
	}

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetStringField(TEXT("prim_path"), PrimPath);

	bool bCleared = false;

	UEAgent::UsdCommon::CaptureUsdErrors(
		[&StageName, &PrimPath, &bCleared]()
		{
			UE::FUsdPrim Prim = UsdLayer_FindPrim(StageName, PrimPath);
			if (!Prim) { return; }

			bCleared = Prim.GetReferences().ClearReferences();
		},
		Result);

	if (TSharedPtr<FJsonObject> Failure = UsdLayer_PrimEditFailure(bCleared, StageName, PrimPath, Result))
	{
		return Failure;
	}

	Result->SetBoolField(TEXT("cleared"), bCleared);
	// References authored on other layers still compose, so the prim re-read is reported, not required.
	const UE::FUsdPrim ReadPrim = UsdLayer_FindPrim(StageName, PrimPath);
	Result->SetBoolField(TEXT("has_references"), ReadPrim && ReadPrim.HasAuthoredReferences());
	return mcp_common::MakeOutcomeReply(Result, bCleared, mcp_common::MeasuredOutcomeError(TEXT("clear_usd_references"), TEXT("cleared")));
}

// ---------------------------------------------------------------------------
// add_usd_payload
// ---------------------------------------------------------------------------
// MCP:add_usd_payload - Add a payload composition arc to a prim (load-on-demand; payloads are NOT loaded by the stage unless an explicit Load rule says so), composing the prim prim_path_for_target of the layer at asset_path, or that layer's defaultPrim when prim_path_for_target is empty (uses_default_prim). The arc is authored on the stage's current edit target layer and stays in memory until save_usd_stage; no undo step. The call fails when USD rejects the arc (added=false, its messages in errors) or the prim then lists no authored payloads (has_arcs=false); an unregistered stage or a missing prim is an error. Read it back with get_usd_prim_metadata (key "payload"). Inverse: clear_usd_payloads (one payload with asset_path).
//   @param stage_name [string!] - Name the stage was registered under.
//   @param prim_path [string!] - Prim that owns the payload.
//   @param asset_path [string!] - Identifier of the layer containing the payload.
//   @param prim_path_for_target [string] - Absolute path of the prim inside the payload layer to compose, e.g. "/Chair". Empty (default) authors an empty target path, which USD resolves to that layer's defaultPrim.
//   @param position [string] - List position (same vocabulary as add_usd_reference). Default "BackOfPrependList".
//   @returns { stage_name: string, prim_path: string, asset_path: string, prim_path_for_target: string, uses_default_prim: bool, added: bool, has_arcs: bool, position: string, errors: [string]? }

TSharedPtr<FJsonObject> HandleAddUsdPayload(const TSharedPtr<FJsonObject>& Params)
{
	FUsdLayerArcRequest Request;
	if (TSharedPtr<FJsonObject> Missing = UsdLayer_ReadArcRequest(Params, Request))
	{
		return Missing;
	}
	const EUsdListPosition Pos = UEAgent::UsdCommon::ParseListPosition(Request.PositionStr);

	TSharedPtr<FJsonObject> Result = Request.NewResult();

	bool bAdded = false;

	UEAgent::UsdCommon::CaptureUsdErrors(
		[&Request, Pos, &bAdded]()
		{
			UE::FUsdPrim Prim = UsdLayer_FindPrim(Request.StageName, Request.PrimPath);
			if (!Prim) { return; }

			const UE::FSdfPayload Payload(Request.AssetPath, Request.TargetPath());
			bAdded = Prim.GetPayloads().AddPayload(Payload, Pos);
		},
		Result);

	if (TSharedPtr<FJsonObject> Failure = UsdLayer_PrimEditFailure(bAdded, Request.StageName, Request.PrimPath, Result))
	{
		return Failure;
	}

	const UE::FUsdPrim ReadPrim = UsdLayer_FindPrim(Request.StageName, Request.PrimPath);
	const FString ArcError = UsdLayer_ArcAddedOutcome(TEXT("add_usd_payload"), TEXT("payloads"), bAdded,
		ReadPrim && ReadPrim.HasAuthoredPayloads(), Result);
	return mcp_common::MakeOutcomeReply(Result, ArcError.IsEmpty(), ArcError);
}

// ---------------------------------------------------------------------------
// clear_usd_payloads
// ---------------------------------------------------------------------------
// MCP:clear_usd_payloads - Remove the payload arcs of a prim: every payload (UsdPayloads::ClearPayloads), or with asset_path the one payload to that layer and target prim (RemovePayload). Inverse of add_usd_payload, which clear_usd_references does not touch; the edit lands on the stage's current edit target layer, as the add did. Irreversible, like every USD composition edit here (no undo). had_payloads and has_payloads are the prim read before and after (UsdPrim::HasAuthoredPayloads). A stage or prim that does not resolve is an error; a prim with no payload is an honest no-op (cleared=false). Save the layer with save_usd_stage. A prim that had payloads and that the edit did not clear fails the call; USD messages come back in errors and do not decide the outcome.
//   @param stage_name [string!] - Name the stage was registered under.
//   @param prim_path [string!] - Prim whose payloads should be removed.
//   @param asset_path [string] - Optional identifier of the payload's layer: only the payload to that layer (and prim_path_for_target) goes.
//   @param prim_path_for_target [string] - With asset_path, the prim inside that layer the payload targets, as given to add_usd_payload. Empty (default) means the default-prim payload add_usd_payload authors when it is given none.
//   @returns { stage_name: string, prim_path: string, asset_path?: string, had_payloads: bool, cleared: bool, has_payloads: bool, errors: [string]? }

TSharedPtr<FJsonObject> HandleClearUsdPayloads(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	FString PrimPath;
	if (TSharedPtr<FJsonObject> Missing = UsdLayer_ReadStageAndPrim(Params, StageName, PrimPath))
	{
		return Missing;
	}
	FString AssetPath;
	Params->TryGetStringField(TEXT("asset_path"), AssetPath);
	FString PrimPathForTarget;
	Params->TryGetStringField(TEXT("prim_path_for_target"), PrimPathForTarget);

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetStringField(TEXT("prim_path"), PrimPath);
	if (!AssetPath.IsEmpty())
	{
		Result->SetStringField(TEXT("asset_path"), AssetPath);
	}

	bool bFound = false;
	bool bHadPayloads = false;
	bool bCleared = false;
	bool bHasPayloads = false;
	UEAgent::UsdCommon::CaptureUsdErrors(
		[&]()
		{
			UE::FUsdPrim Prim = UsdLayer_FindPrim(StageName, PrimPath);
			if (!Prim) { return; }
			bFound = true;
			bHadPayloads = Prim.HasAuthoredPayloads();
			if (!bHadPayloads) { return; }
			if (AssetPath.IsEmpty())
			{
				bCleared = Prim.GetPayloads().ClearPayloads();
			}
			else
			{
				// The same target add_usd_payload authors: an empty prim_path_for_target is the default prim.
				const UE::FSdfPayload Payload(AssetPath, UsdLayer_ArcTargetPath(PrimPathForTarget));
				bCleared = Prim.GetPayloads().RemovePayload(Payload);
			}
			bHasPayloads = Prim.HasAuthoredPayloads();
		},
		Result);

	if (!bFound)
	{
		// UsdLayer_PrimEditFailure names the stage or prim that does not resolve; it marks nothing when USD raised
		// errors, so the call is failed here in every case: no prim was edited.
		if (TSharedPtr<FJsonObject> Failure = UsdLayer_PrimEditFailure(false, StageName, PrimPath, Result))
		{
			return Failure;
		}
		return UEAgent::UsdCommon::FailReply(Result, FString::Printf(
			TEXT("clear_usd_payloads: prim '%s' of stage '%s' could not be resolved (see errors); nothing was cleared"), *PrimPath, *StageName));
	}
	// USD messages captured during the edit stay in errors; the measured outcome below decides the call.
	Result->SetBoolField(TEXT("had_payloads"), bHadPayloads);
	Result->SetBoolField(TEXT("cleared"), bCleared && bHadPayloads);
	Result->SetBoolField(TEXT("has_payloads"), bHasPayloads);
	// No payload is an honest no-op; a prim that had payloads and that the edit did not clear is a failure.
	return mcp_common::MakeOutcomeReply(Result, !bHadPayloads || bCleared,
		mcp_common::MeasuredOutcomeError(TEXT("clear_usd_payloads"), TEXT("cleared")));
}

// ---------------------------------------------------------------------------
// mute_usd_layer
// ---------------------------------------------------------------------------
// MCP:mute_usd_layer - Mute and unmute layers of a registered USD stage in one atomic call (UsdStage::MuteAndUnmuteLayers): a muted layer's opinions drop out of composition until it is unmuted. Muting is stage state held in memory: no layer file changes and save_usd_stage does not record it. Read layer identifiers, and confirm is_muted afterwards, with list_usd_stage_layers; to send edits to a layer use set_usd_edit_target instead, and to show one layer alone on a stage actor isolate_usd_layer. muted and unmuted echo the identifiers sent; mismatched lists the ones the stage does not read in the requested state (IsLayerMuted), and any fails the call. Muting a layer already muted changes nothing, so a repeat call is harmless. An unregistered stage_name is an error (success=false); USD complaints come back in errors. No undo step.
//   @param stage_name [string!] - Name the stage was registered under by open_usd_stage or create_usd_stage (list_usd_stages shows it), e.g. "Shot010".
//   @param mute_paths [array] - Layer identifiers to mute, as list_usd_stage_layers reports them, e.g. ["C:/Shots/lighting.usda"]; non-string or empty entries are skipped. Empty/missing is allowed (no-op on the mute side).
//   @param unmute_paths [array] - Layer identifiers to unmute, same form as mute_paths. Empty/missing is allowed (no-op on the unmute side).
//   @returns { stage_name: string, muted: [string], unmuted: [string], mismatched: [string], errors: [string]? }

TSharedPtr<FJsonObject> HandleMuteUsdLayer(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("stage_name"), StageName)) { return Missing; }

	const TArray<FString> MutePaths   = UsdLayer_ReadStringArray(Params, TEXT("mute_paths"));
	const TArray<FString> UnmutePaths = UsdLayer_ReadStringArray(Params, TEXT("unmute_paths"));

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);
	Result->SetArrayField(TEXT("muted"),   mcp_common::StringsToJson(MutePaths));
	Result->SetArrayField(TEXT("unmuted"), mcp_common::StringsToJson(UnmutePaths));

	bool bStageOk = false;
	UEAgent::UsdCommon::CaptureUsdErrors(
		[&StageName, &MutePaths, &UnmutePaths, &bStageOk]()
		{
			UE::FUsdStage Stage = UsdLayer_FindStage(StageName);
			if (!Stage) { return; }

			// MuteAndUnmuteLayers operates on the full list atomically — caller
			// is responsible for composing the desired mute+unmute set in ONE
			// call (per the pxr:: API contract).
			Stage.MuteAndUnmuteLayers(MutePaths, UnmutePaths);
			bStageOk = true;
		},
		Result);

	if (!bStageOk && !Result->HasField(TEXT("errors")))
	{
		return UEAgent::UsdCommon::FailReply(Result, FString::Printf(TEXT("Stage '%s' could not be resolved"), *StageName));
	}

	// The re-read: every layer asked muted reads muted on the stage, every layer asked unmuted reads unmuted.
	TArray<FString> Mismatched;
	if (const UE::FUsdStage Stage = UsdLayer_FindStage(StageName))
	{
		for (const FString& Path : MutePaths)
		{
			if (!Stage.IsLayerMuted(Path))
			{
				Mismatched.Add(Path);
			}
		}
		for (const FString& Path : UnmutePaths)
		{
			if (Stage.IsLayerMuted(Path))
			{
				Mismatched.Add(Path);
			}
		}
	}
	else
	{
		Mismatched.Append(MutePaths);
		Mismatched.Append(UnmutePaths);
	}
	Result->SetArrayField(TEXT("mismatched"), mcp_common::StringsToJson(Mismatched));
	return mcp_common::MakeOutcomeReply(Result, Mismatched.Num() == 0, FString::Printf(
		TEXT("mute_usd_layer: the stage does not read the requested mute state for %s"), *FString::Join(Mismatched, TEXT(", "))));
}

// ---------------------------------------------------------------------------
// set_usd_edit_target
// ---------------------------------------------------------------------------
// MCP:set_usd_edit_target - Choose the layer of a registered USD stage that later authoring writes to (its edit target): define_usd_prim, set_usd_attribute_value, add_usd_reference and the other USD edit tools then land on that layer. Without layer_index it targets the stage's root layer. Indices are the ones list_usd_stage_layers reports (its root_layer_index, is_root and is_session say which is which): the session layer and its sublayers come first, so the root is usually 1, and a session layer is in-memory only. edit_target is read back from the stage and the call fails if it is not the chosen layer. The choice is stage state held in memory, written to no file; save_usd_stage writes the root layer and its dirty sublayers but never a session layer, so edits aimed at a session layer are lost with the stage. Idempotent; no undo step. An unregistered stage_name, a layer_index that is not an integer or is outside the stack is an error (success=false) and the target stays as it was.
//   @param stage_name [string!] - Name the stage was registered under by open_usd_stage or create_usd_stage (list_usd_stages shows it), e.g. "Shot010".
//   @param layer_index [integer] - Optional 0-based index into the stage's full layer stack, as list_usd_stage_layers lists it: the session layer and its sublayers first, then the root layer and its sublayers. Omitted: the root layer (root_layer_index), usually 1.
//   @returns { stage_name: string, layer_index: int, layer_index_defaulted: bool, edit_target: string, edit_target_real_path: string, is_root: bool, is_session: bool, errors: [string]? } -- edit_target is read back from the stage

TSharedPtr<FJsonObject> HandleSetUsdEditTarget(const TSharedPtr<FJsonObject>& Params)
{
	FString StageName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("stage_name"), StageName)) { return Missing; }

	// layer_index counts in the same enumeration list_usd_stage_layers reports; omitted, the root layer.
	int32 LayerIndex = INDEX_NONE;
	const bool bIndexIsNumber = Params->TryGetNumberField(TEXT("layer_index"), LayerIndex);
	const bool bIndexGiven = Params->HasField(TEXT("layer_index"));
	if (bIndexGiven && !bIndexIsNumber)
	{
		return mcp_common::MakeErrorReply(TEXT("layer_index must be an integer"));
	}

	TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("stage_name"), StageName);

	UE::FUsdStage Stage = UsdLayer_FindStage(StageName);
	if (!Stage)
	{
		return UEAgent::UsdCommon::FailReply(Result, FString::Printf(TEXT("Stage '%s' could not be resolved"), *StageName));
	}

	// Every check runs before SetEditTarget, so a refused call leaves the edit target as it was.
	const FUsdLayerStackView View = UsdLayer_StackView(Stage);
	if (!bIndexGiven)
	{
		LayerIndex = View.RootIndex;
	}
	Result->SetNumberField(TEXT("layer_index"), LayerIndex);
	Result->SetBoolField(TEXT("layer_index_defaulted"), !bIndexGiven);
	if (LayerIndex < 0 || LayerIndex >= View.Layers.Num())
	{
		return UEAgent::UsdCommon::FailReply(Result, bIndexGiven
			? FString::Printf(TEXT("layer_index %d out of range [0, %d)"), LayerIndex, View.Layers.Num())
			: FString(TEXT("the stage's root layer is not in its layer stack; pass layer_index")));
	}
	const UE::FSdfLayer Layer = View.Layers[LayerIndex];
	if (!Layer)
	{
		return UEAgent::UsdCommon::FailReply(Result, FString::Printf(TEXT("layer at index %d is invalid"), LayerIndex));
	}

	UEAgent::UsdCommon::CaptureUsdErrors([&Stage, &Layer]() { Stage.SetEditTarget(Layer); }, Result);

	// Read back from the stage: the edit target it now has, not the layer that was asked for.
	const UE::FSdfLayer NowTarget = Stage.GetEditTarget();
	const FString WantedId = Layer.GetIdentifier();
	const bool bApplied = NowTarget && NowTarget.GetIdentifier().Equals(WantedId, ESearchCase::CaseSensitive);
	Result->SetStringField(TEXT("edit_target"), NowTarget ? NowTarget.GetIdentifier() : FString());
	Result->SetStringField(TEXT("edit_target_real_path"), NowTarget ? NowTarget.GetRealPath() : FString());
	Result->SetBoolField(TEXT("is_root"), LayerIndex == View.RootIndex);
	Result->SetBoolField(TEXT("is_session"), LayerIndex < View.SessionCount);
	return mcp_common::MakeOutcomeReply(Result, bApplied,
		FString::Printf(TEXT("the stage's edit target is not the layer at index %d after SetEditTarget"), LayerIndex));
}

const McpCommandFamilies::FRegistrar Registration =
{
	{ TEXT("add_usd_internal_reference"), &HandleAddUsdInternalReference },
	{ TEXT("add_usd_payload"), &HandleAddUsdPayload },
	{ TEXT("add_usd_reference"), &HandleAddUsdReference },
	{ TEXT("clear_usd_payloads"), &HandleClearUsdPayloads },
	{ TEXT("clear_usd_references"), &HandleClearUsdReferences },
	{ TEXT("insert_usd_sublayer"), &HandleInsertUsdSublayer },
	{ TEXT("list_usd_stage_layers"), &HandleListUsdStageLayers },
	{ TEXT("mute_usd_layer"), &HandleMuteUsdLayer },
	{ TEXT("remove_usd_sublayer"), &HandleRemoveUsdSublayer },
	{ TEXT("set_usd_edit_target"), &HandleSetUsdEditTarget },
};
} // namespace UEAgentUsdLayerCommands
