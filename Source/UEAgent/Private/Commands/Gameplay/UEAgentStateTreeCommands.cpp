// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"
#include "Misc/EngineVersionComparison.h" // UE_VERSION_OLDER_THAN: the UE 5.7 paths

#include "AssetRegistry/AssetRegistryModule.h"
#include "Misc/PackageName.h"
#include "StateTree.h"
#include "StateTreeEditorData.h"
#include "StateTreeSchema.h"
#include "MCPStateTreeSchema.h"
#include "StateTreeState.h"
#include "StateTreeTypes.h"
#include "StructUtils/PropertyBag.h"
#include "PropertyBindingTypes.h"   // UE::PropertyBinding::FPropertyCreationDescriptor for add_state_tree_parameter
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
// Task/condition node authoring + compile.
#include "StateTreeEditorNode.h"
#include "StateTreeTaskBase.h"
#include "StateTreeConditionBase.h"
// State completion aggregation enum + tree-scoped evaluators.
#include "StateTreeTasksStatus.h"     // EStateTreeTaskCompletionType { All, Any } for set_state_completion_type
#include "StateTreeEvaluatorBase.h"   // FStateTreeEvaluatorBase::StaticStruct() for add_evaluator
#include "StateTreeConsiderationBase.h"        // FStateTreeConsiderationBase::StaticStruct() for add_consideration
#include "Components/StateTreeComponent.h"     // UStateTreeComponent + StateTreeRef for set_state_tree_component_parameter_override
#include "GameplayTagContainer.h"              // FGameplayTag parsing for set_state_transition event_tag
#include "StateTreeEditingSubsystem.h"
#include "StateTreeCompilerLog.h"
#include "Logging/TokenizedMessage.h"
#include "UObject/UObjectGlobals.h"
// Property bindings (parameter -> task input).
#include "StateTreeEditorPropertyBindings.h"   // FStateTreeEditorPropertyBindings::AddStateTreeBinding/GetBindings
#include "StateTreePropertyBindings.h"          // FStateTreePropertyPathBinding
#include "PropertyBindingPath.h"                // FPropertyBindingPath (PropertyBindingUtils)
// list_state_trees enumerates through the AssetRegistry.
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/ARFilter.h"
// Reflection-driven get/set on task/condition/evaluator instance
// structs; uses FJsonObjectConverter (engine standard) for struct<->json round-trip
// and TObjectIterator<UScriptStruct> to discover registered task/condition/evaluator
// types without engine-doc lookup.
#include "JsonObjectConverter.h"
#include "UObject/UObjectIterator.h"
#include "UObject/Class.h"  // CLASS_Abstract (ListDerivedStructs filter)
// Component-side state tree resolution: TActorIterator over the editor world.
#include "EngineUtils.h"

/**
 * State Tree commands.
 *
 * Wraps the engine's StateTree plugin (UStateTree + UStateTreeEditorData) so an LLM can author state tree
 * assets: create the tree, add states (top-level SubTrees), wire transitions between them, set the root by
 * name, add typed parameters to the root parameter bag, attach tasks, conditions, evaluators and
 * considerations, bind properties, and compile.
 */
namespace UEAgentStateTreeCommands
{

// MCP-DOMAIN: StateTree

namespace
{
	/**
	 * Recursive walk helper for UStateTreeState. Uses a member function via
	 * a static-local trampoline to avoid std::function (which requires
	 * <functional> and adds overhead for headless tooling).
	 */
	struct FStateWalker
	{
		UStateTreeState* Target = nullptr;
		FName WantName;

		/** Returns the matching state or nullptr. Mutates `this`. */
		UStateTreeState* FindRecursive(UStateTreeState* S)
		{
			if (!S) { return nullptr; }
			if (S->Name == WantName) { return S; }
			for (UStateTreeState* Child : S->Children)
			{
				if (UStateTreeState* Hit = FindRecursive(Child)) { return Hit; }
			}
			return nullptr;
		}
	};

	UStateTreeState* FindStateByName(UStateTreeEditorData* ED, FName Name)
	{
		if (!ED) { return nullptr; }
		FStateWalker Walker;
		Walker.WantName = Name;
		for (UStateTreeState* SubTree : ED->SubTrees)
		{
			if (UStateTreeState* Hit = Walker.FindRecursive(SubTree)) { return Hit; }
		}
		return nullptr;
	}

	int32 CountStatesRecursive(UStateTreeState* S)
	{
		if (!S) { return 0; }
		int32 N = 1;
		for (UStateTreeState* Child : S->Children) { N += CountStatesRecursive(Child); }
		return N;
	}

	/** Resolve a UScriptStruct by short reflected name or /Script path. */
	UScriptStruct* ResolveScriptStructByName(const FString& Name)
	{
		if (Name.IsEmpty()) { return nullptr; }
		if (Name.Contains(TEXT(".")) || Name.StartsWith(TEXT("/Script")))
		{
			if (UScriptStruct* S = FindObject<UScriptStruct>(nullptr, *Name)) { return S; }
		}
		if (UScriptStruct* S = FindFirstObject<UScriptStruct>(*Name, EFindFirstObjectOptions::NativeFirst))
		{
			return S;
		}
		// UHT strips the leading 'F' from struct reflection names; retry without it.
		if (Name.StartsWith(TEXT("F")) && Name.Len() > 1)
		{
			if (UScriptStruct* S = FindFirstObject<UScriptStruct>(*Name.RightChop(1), EFindFirstObjectOptions::NativeFirst))
			{
				return S;
			}
		}
		return nullptr;
	}

	/** Map an enum value name (short or qualified) to its value. */
	template<typename TEnum>
	bool ResolveEnumByName(const FString& Name, TEnum& OutValue)
	{
		const UEnum* E = StaticEnum<TEnum>();
		if (!E) { return false; }
		int64 V = E->GetValueByNameString(Name);
		if (V == INDEX_NONE)
		{
			V = E->GetValueByNameString(E->GetName() + TEXT("::") + Name);
		}
		if (V == INDEX_NONE) { return false; }
		OutValue = static_cast<TEnum>(V);
		return true;
	}

	/** Short display name for an enum value. */
	template<typename TEnum>
	FString EnumToName(TEnum Value)
	{
		const UEnum* E = StaticEnum<TEnum>();
		return E ? E->GetNameStringByValue(static_cast<int64>(Value)) : FString(TEXT("Unknown"));
	}

	/** Load the UStateTree at TreePath and return its EditorData; on failure returns nullptr and fills OutError. */
	UStateTreeEditorData* StateTree_LoadEditorData(const FString& TreePath, const TCHAR* NoEditorDataError,
		UStateTree*& OutTree, TSharedPtr<FJsonObject>& OutError)
	{
		OutTree = LoadObject<UStateTree>(nullptr, *TreePath);
		if (!OutTree)
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Cannot load state tree: %s"), *TreePath));
			return nullptr;
		}
		UStateTreeEditorData* ED = Cast<UStateTreeEditorData>(OutTree->EditorData);
		if (!ED)
		{
			OutError = mcp_common::MakeErrorReply(NoEditorDataError);
		}
		return ED;
	}

	/** StateTree_LoadEditorData for the tree named by the required tree_path param. */
	UStateTreeEditorData* StateTree_ResolveEditorData(const TSharedPtr<FJsonObject>& Params, const TCHAR* NoEditorDataError,
		UStateTree*& OutTree, TSharedPtr<FJsonObject>& OutError)
	{
		OutTree = nullptr;
		FString TreePath;
		if (!Params->TryGetStringField(TEXT("tree_path"), TreePath) || TreePath.IsEmpty())
		{
			OutError = mcp_common::MakeErrorReply(TEXT("tree_path is required"));
			return nullptr;
		}
		return StateTree_LoadEditorData(TreePath, NoEditorDataError, OutTree, OutError);
	}

	/** Load tree + EditorData + find a named state; on failure returns nullptr and fills OutError. */
	UStateTreeState* ResolveTreeAndState(
		const TSharedPtr<FJsonObject>& Params, const TCHAR* StateField,
		UStateTree*& OutTree, UStateTreeEditorData*& OutED, TSharedPtr<FJsonObject>& OutError)
	{
		OutTree = nullptr; OutED = nullptr; OutError.Reset();
		FString TreePath, StateName;
		if (!Params->TryGetStringField(TEXT("tree_path"), TreePath) || TreePath.IsEmpty())
		{
			OutError = mcp_common::MakeErrorReply(TEXT("tree_path is required"));
			return nullptr;
		}
		if (!Params->TryGetStringField(StateField, StateName) || StateName.IsEmpty())
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("%s is required"), StateField));
			return nullptr;
		}
		OutED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), OutTree, OutError);
		if (!OutED) { return nullptr; }
		UStateTreeState* State = FindStateByName(OutED, FName(*StateName));
		if (!State)
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("State not found: %s"), *StateName));
		}
		return State;
	}

	int32 StateTree_CountAllStates(UStateTreeEditorData* ED)
	{
		int32 Count = 0;
		for (UStateTreeState* Sub : ED->SubTrees) { Count += CountStatesRecursive(Sub); }
		return Count;
	}

	/** A reply payload that starts with Tree's tree_path. */
	TSharedPtr<FJsonObject> StateTree_NewTreeData(const UStateTree* Tree)
	{
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		Data->SetStringField(TEXT("tree_path"), Tree->GetPathName());
		return Data;
	}

	/** StateTree_NewTreeData followed by State's state_name. */
	TSharedPtr<FJsonObject> StateTree_NewStateData(const UStateTree* Tree, const UStateTreeState* State)
	{
		TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
		Data->SetStringField(TEXT("state_name"), State->Name.ToString());
		return Data;
	}

	/** Resolve a node struct by name and require it to derive from Base; on failure returns nullptr and fills OutError. */
	UScriptStruct* StateTree_ResolveNodeStruct(const FString& StructName, const UScriptStruct* Base,
		const FString& NotFoundError, TSharedPtr<FJsonObject>& OutError)
	{
		UScriptStruct* Struct = ResolveScriptStructByName(StructName);
		if (!Struct)
		{
			OutError = mcp_common::MakeErrorReply(NotFoundError);
			return nullptr;
		}
		if (!Struct->IsChildOf(Base))
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("%s does not derive from %s"), *Struct->GetName(), *Base->GetName()));
			return nullptr;
		}
		return Struct;
	}

#if UE_VERSION_OLDER_THAN(5, 8, 0)
	/**
	 * UE 5.7 has no FStateTreeEditorNode::InitializeAs (added in 5.8). The same steps as the 5.8 implementation:
	 * reset the node, initialize it as NodeStruct with a new ID, then create its instance data and execution
	 * runtime data -- a struct in place, a class as a transactional UObject under Outer.
	 */
	void StateTree_InitializeEditorNode(FStateTreeEditorNode& EditorNode, UObject* Outer, const UScriptStruct* NodeStruct)
	{
		EditorNode.Reset();
		EditorNode.Node.InitializeAs(NodeStruct);
		EditorNode.ID = FGuid::NewGuid();

		const FStateTreeNodeBase& NodeBase = EditorNode.Node.Get<FStateTreeNodeBase>();
		if (const UScriptStruct* InstanceType = Cast<const UScriptStruct>(NodeBase.GetInstanceDataType()))
		{
			EditorNode.Instance.InitializeAs(InstanceType);
		}
		else if (const UClass* InstanceClass = Cast<const UClass>(NodeBase.GetInstanceDataType()))
		{
			EditorNode.InstanceObject = NewObject<UObject>(Outer, InstanceClass, FName(), RF_Transactional);
		}

		if (const UScriptStruct* RuntimeType = Cast<const UScriptStruct>(NodeBase.GetExecutionRuntimeDataType()))
		{
			EditorNode.ExecutionRuntimeData.InitializeAs(RuntimeType);
		}
		else if (const UClass* RuntimeClass = Cast<const UClass>(NodeBase.GetExecutionRuntimeDataType()))
		{
			EditorNode.ExecutionRuntimeDataObject = NewObject<UObject>(Outer, RuntimeClass, FName(), RF_Transactional);
		}
	}

#endif

	/**
	 * Append a node of NodeType, with its default values, to Items (the editor's add-node path, outer ED) and read
	 * it back: true when Items holds one node more than before and its last node is a NodeType node with an ID.
	 */
	bool StateTree_AppendNode(TArray<FStateTreeEditorNode>& Items, UStateTreeEditorData* ED, UScriptStruct* NodeType)
	{
		const int32 CountBefore = Items.Num();
		FStateTreeEditorNode& Node = Items.AddDefaulted_GetRef();
#if UE_VERSION_OLDER_THAN(5, 8, 0)
		StateTree_InitializeEditorNode(Node, ED, NodeType);
#else
		Node.InitializeAs(ED, NodeType);
#endif
		return Items.Num() == CountBefore + 1
			&& Items.Last().Node.GetScriptStruct() == NodeType
			&& Items.Last().ID.IsValid();
	}

	/** The tree's root parameter named Name, or nullptr. */
	const FPropertyBagPropertyDesc* StateTree_FindRootParameter(const UStateTreeEditorData* ED, FName Name)
	{
		if (const UPropertyBag* Bag = ED->GetRootParametersPropertyBag().GetPropertyBagStruct())
		{
			for (const FPropertyBagPropertyDesc& Desc : Bag->GetPropertyDescs())
			{
				if (Desc.Name == Name) { return &Desc; }
			}
		}
		return nullptr;
	}

	int32 StateTree_RootParameterCount(const UStateTreeEditorData* ED)
	{
		const UPropertyBag* Bag = ED->GetRootParametersPropertyBag().GetPropertyBagStruct();
		return Bag ? Bag->GetPropertyDescs().Num() : 0;
	}

	/** [{ index, class, instance_id }] of a node list. */
	TArray<TSharedPtr<FJsonValue>> StateTree_NodeListToJson(const TArray<FStateTreeEditorNode>& Nodes)
	{
		TArray<TSharedPtr<FJsonValue>> NodesJson;
		NodesJson.Reserve(Nodes.Num());
		for (int32 i = 0; i < Nodes.Num(); ++i)
		{
			const FStateTreeEditorNode& N = Nodes[i];
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetNumberField(TEXT("index"),       i);
			Entry->SetStringField(TEXT("class"),       N.Node.GetScriptStruct() ? N.Node.GetScriptStruct()->GetName() : TEXT(""));
			Entry->SetStringField(TEXT("instance_id"), N.ID.ToString());
			NodesJson.Add(MakeShared<FJsonValueObject>(Entry));
		}
		return NodesJson;
	}

	/**
	 * Remove Items[Index] (Owner->Modify() first, the tree saved after), add removed, remaining and saved to Data and
	 * return Command's reply. removed is read back (the list holds one item fewer); success needs it and the save,
	 * a failed save adding save_error. An out-of-range Index removes and saves nothing, adds OutOfRangeNote as note
	 * and succeeds: the idempotent no-op, whose removed false and remaining are read from the untouched list, and
	 * whose verification names that index read.
	 */
	template <typename ItemType>
	TSharedPtr<FJsonObject> StateTree_RemoveAtIndex(const TSharedPtr<FJsonObject>& Data, UStateTree* Tree, UObject* Owner,
		TArray<ItemType>& Items, int32 Index, const TCHAR* OutOfRangeNote, const TCHAR* Command)
	{
		if (!Items.IsValidIndex(Index))
		{
			Data->SetBoolField  (TEXT("removed"),   false);
			Data->SetNumberField(TEXT("remaining"), Items.Num());
			Data->SetBoolField  (TEXT("saved"),     false);
			Data->SetStringField(TEXT("note"),      OutOfRangeNote);
			return mcp_common::MakeNoChangeReply(Data, TEXT("TArray::IsValidIndex on the list holds no item at that index"),
				FString::Printf(TEXT("Index %d is outside the %d item(s) of the list; nothing was removed or saved."), Index, Items.Num()));
		}
		const int32 CountBefore = Items.Num();
		Owner->Modify();
		Items.RemoveAt(Index, 1, EAllowShrinking::No);
		const bool bRemoved = Items.Num() == CountBefore - 1;
		FString SaveError;
		const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);
		Data->SetBoolField  (TEXT("removed"),   bRemoved);
		Data->SetNumberField(TEXT("remaining"), Items.Num());
		const bool bOk = bRemoved && bSaved;
		mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
		return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(Command));
	}

	/** Map a friendly type string to EPropertyBagPropertyType. */
	EPropertyBagPropertyType MapFriendlyType(const FString& Friendly)
	{
		const FString T = Friendly.ToLower();
		if (T == TEXT("bool"))   { return EPropertyBagPropertyType::Bool; }
		if (T == TEXT("byte"))   { return EPropertyBagPropertyType::Byte; }
		if (T == TEXT("int") || T == TEXT("int32"))  { return EPropertyBagPropertyType::Int32; }
		if (T == TEXT("int64"))  { return EPropertyBagPropertyType::Int64; }
		if (T == TEXT("float"))  { return EPropertyBagPropertyType::Float; }
		if (T == TEXT("double")) { return EPropertyBagPropertyType::Double; }
		if (T == TEXT("name"))   { return EPropertyBagPropertyType::Name; }
		if (T == TEXT("string") || T == TEXT("fstring")) { return EPropertyBagPropertyType::String; }
		if (T == TEXT("text"))   { return EPropertyBagPropertyType::Text; }
		if (T == TEXT("object")) { return EPropertyBagPropertyType::Object; }
		if (T == TEXT("class"))  { return EPropertyBagPropertyType::Class; }
		if (T == TEXT("struct")) { return EPropertyBagPropertyType::Struct; }
		return EPropertyBagPropertyType::String;
	}
}

// ---------------------------------------------------------------------------
// create_state_tree
// ---------------------------------------------------------------------------
// MCP:create_state_tree - Create a StateTree asset at package_path/tree_name (or load the one already there), giving it any missing editor data, the plugin UMCPStateTreeSchema when it has no schema and a Root state when it has no states, then compile and save it. Returns tree_path, state_count, created and saved.
//   @param tree_name - Asset name without path, e.g. "ST_Guard"; an asset of another class with that name is an error.
//   @param package_path - Content folder for the asset, e.g. "/Game/AI" (default /Game/MCP).
//   @returns { tree_path, tree_name, state_count, created, saved }
TSharedPtr<FJsonObject> HandleCreateStateTree(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreeName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_name"), TreeName)) { return Missing; }
	FString PackagePath = mcp_common::DefaultAssetFolder();
	Params->TryGetStringField(TEXT("package_path"), PackagePath);

	const FString FullPath = PackagePath / TreeName;
	FString CreateError;
	bool bCreated = false;
	UStateTree* Tree = mcp_common::CreateOrLoadAsset<UStateTree>(FullPath, CreateError, &bCreated);
	if (!Tree)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Failed to create or load state tree: %s"), *CreateError));
	}

	UStateTreeEditorData* ED = Cast<UStateTreeEditorData>(Tree->EditorData);
	if (!ED)
	{
		ED = NewObject<UStateTreeEditorData>(Tree, FName(), RF_Transactional);
		Tree->EditorData = ED;
	}
	if (!ED->Schema)
	{
		// Concrete plugin schema: the abstract UStateTreeSchema base trips the abstract-class
		// ensure and gets nulled out on save, leaving the saved asset schema-less.
		ED->Schema = NewObject<UMCPStateTreeSchema>(ED, UMCPStateTreeSchema::StaticClass(),
			FName(), RF_Transactional);
	}

	int32 StateCount = 0;
	if (ED->SubTrees.Num() == 0)
	{
		UStateTreeState& Root = ED->AddRootState();
		Root.ID = FGuid::NewGuid();
		StateCount = 1;
	}
	else
	{
		StateCount = StateTree_CountAllStates(ED);
	}

	Tree->CompileIfChanged();
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree);

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("tree_name"), Tree->GetName());
	Data->SetNumberField(TEXT("state_count"), StateCount);
	Data->SetBoolField(TEXT("created"), bCreated);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("create_state_tree"));
}

// ---------------------------------------------------------------------------
// add_state
// ---------------------------------------------------------------------------
// MCP:add_state - Add a top-level state of type State (a new SubTree; it cannot create a child of another state) to an existing StateTree asset, then compile and save it; there is no undo step. Create the tree first with create_state_tree; then fill the state with add_state_task, add_state_transition and add_consideration, make it the root with set_state_tree_root, change its type with set_state_type, delete it with remove_state and read the hierarchy back with get_state_tree_info. Idempotent: when a state at any depth already has that name (case-insensitive), nothing is changed or saved and already_existed is true. A tree that does not load or has no editor data is an error; a failed save (for example while PIE runs) makes success false with the state only in memory.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as create_state_tree or list_state_trees (trees[].path) returns it.
//   @param state_name - Name of the new state, e.g. "Patrol"; it should be unique in the whole tree, because every other state command finds a state by this name (the first match, depth-first).
//   @returns { tree_path, state_name, state_count, already_existed, added, saved }
TSharedPtr<FJsonObject> HandleAddState(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, StateName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("state_name"), StateName)) { return Missing; }

	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
	if (!ED) { return Err; }

	// A state of that name already in the tree is the no-op success: the hierarchy was read and holds it.
	if (UStateTreeState* Existing = FindStateByName(ED, FName(*StateName)))
	{
		TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
		Data->SetStringField(TEXT("state_name"), StateName);
		Data->SetNumberField(TEXT("state_count"), StateTree_CountAllStates(ED));
		Data->SetBoolField(TEXT("already_existed"), true);
		Data->SetBoolField(TEXT("added"), false);
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data, TEXT("FindStateByName (depth-first walk of the hierarchy) found a state of that name"));
	}

	const int32 StatesBefore = StateTree_CountAllStates(ED);
	UStateTreeState& NewState = ED->AddSubTree(FName(*StateName));
	NewState.ID = FGuid::NewGuid();
	Tree->CompileIfChanged();
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	// The hierarchy read back: one state more, and the name now finds the new state.
	const int32 StatesAfter = StateTree_CountAllStates(ED);
	const bool bAdded = StatesAfter == StatesBefore + 1 && FindStateByName(ED, FName(*StateName)) == &NewState;
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("state_name"), StateName);
	Data->SetNumberField(TEXT("state_count"), StatesAfter);
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state")));
}

// ---------------------------------------------------------------------------
// add_state_transition
// ---------------------------------------------------------------------------
// MCP:add_state_transition - Append a transition from from_state to to_state on a StateTree asset (trigger OnStateCompleted, type GotoState), then compile and save it; each call adds another one. event_name only fills RequiredEvent, which matters with an OnEvent trigger: set that with set_state_transition. Returns transition_count and saved.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param from_state - Name of the source state, which owns the new transition.
//   @param to_state - Name of the target state the transition goes to.
//   @param event_name - Gameplay tag stored as the transition RequiredEvent, e.g. "AI.Event.Alert"; a tag that is not registered is ignored without error.
//   @returns { tree_path, from_state, to_state, event_name, transition_count, added, saved }
TSharedPtr<FJsonObject> HandleAddStateTransition(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, FromState, ToState;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("from_state"), FromState)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("to_state"), ToState)) { return Missing; }
	FString EventName;
	Params->TryGetStringField(TEXT("event_name"), EventName);

	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
	if (!ED) { return Err; }

	UStateTreeState* From = FindStateByName(ED, FName(*FromState));
	UStateTreeState* To   = FindStateByName(ED, FName(*ToState));
	if (!From)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Source state not found: %s"), *FromState));
	}
	if (!To)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Target state not found: %s"), *ToState));
	}

	const int32 TransitionsBefore = From->Transitions.Num();
	const FGuid NewTransitionId = FGuid::NewGuid();
	FStateTreeTransition& T = From->AddTransition(
		EStateTreeTransitionTrigger::OnStateCompleted,
		EStateTreeTransitionType::GotoState,
		To);
	T.ID = NewTransitionId;
	T.State = To->GetLinkToState();
	if (!EventName.IsEmpty())
	{
		FGameplayTag EventTag = FGameplayTag::RequestGameplayTag(FName(*EventName), false);
		if (EventTag.IsValid())
		{
			T.RequiredEvent.Tag = EventTag;
		}
	}

	Tree->CompileIfChanged();
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	// The source state read back: one transition more, and the new one (found by its ID) links to the target.
	const FStateTreeTransition* Added = From->Transitions.FindByPredicate(
		[&NewTransitionId](const FStateTreeTransition& Candidate) { return Candidate.ID == NewTransitionId; });
	const bool bAdded = From->Transitions.Num() == TransitionsBefore + 1 && Added && Added->State.ID == To->ID;
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("from_state"), FromState);
	Data->SetStringField(TEXT("to_state"), ToState);
	Data->SetStringField(TEXT("event_name"), EventName);
	Data->SetNumberField(TEXT("transition_count"), From->Transitions.Num());
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state_transition")));
}

// ---------------------------------------------------------------------------
// set_state_tree_root
// ---------------------------------------------------------------------------
// MCP:set_state_tree_root - Make a top-level state the root of a StateTree asset by moving it to the first SubTree slot, then compile and save it. A nested state is refused. Returns root_state, set (read back: the state is first), already_root (it was first already: nothing moved or saved) and saved; a failed save makes success false.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param root_state_name - Name of a top-level state, such as one made by add_state; a state nested under another is refused.
//   @returns { tree_path, root_state, already_root, set, saved }
TSharedPtr<FJsonObject> HandleSetStateTreeRoot(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, RootStateName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("root_state_name"), RootStateName)) { return Missing; }

	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
	if (!ED) { return Err; }

	UStateTreeState* Target = FindStateByName(ED, FName(*RootStateName));
	if (!Target)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("State not found: %s"), *RootStateName));
	}
	bool bIsTopLevel = false;
	for (UStateTreeState* Sub : ED->SubTrees)
	{
		if (Sub == Target) { bIsTopLevel = true; break; }
	}
	if (!bIsTopLevel)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("State '%s' is nested under another state; only top-level SubTrees can be root"),
				*RootStateName));
	}
	// Already first: nothing is moved or saved.
	const bool bAlreadyRoot = ED->SubTrees[0] == Target;
	bool bSaved = false;
	FString SaveError;
	if (!bAlreadyRoot)
	{
		ED->SubTrees.Remove(Target);
		ED->SubTrees.Insert(Target, 0);
		Tree->CompileIfChanged();
		bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);
	}

	// The tree read back: the state is the first SubTree; a move must also have reached disk.
	const bool bSet = ED->SubTrees[0] == Target;
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("root_state"), RootStateName);
	Data->SetBoolField(TEXT("already_root"), bAlreadyRoot);
	Data->SetBoolField(TEXT("set"), bSet);
	if (bAlreadyRoot)
	{
		Data->SetBoolField(TEXT("saved"), false);
	}
	else
	{
		mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	}
	const bool bOk = bSet && (bAlreadyRoot || bSaved);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("set_state_tree_root")));
}

// ---------------------------------------------------------------------------
// add_state_tree_parameter  — real implementation via CreateRootProperties
//   RootParameterPropertyBag is a private UPROPERTY; the public mutation path is
//   UStateTreeEditorData::CreateRootProperties(TArrayView<FPropertyCreationDescriptor>)
//   (FPropertyCreationDescriptor lives in PropertyBindingUtils).
//   Build one descriptor (name + scalar type) and read back via the public
//   GetRootParametersPropertyBag() getter.
// ---------------------------------------------------------------------------
// MCP:add_state_tree_parameter - Add a typed parameter to the root parameter bag of a StateTree asset (the parameters that bindings and per-component overrides read), in one undo step, then save the asset without compiling it. Idempotent: when the tree already has a parameter of that name (case-insensitive) and type, nothing is changed or saved and the reply says added false and already_existed true; the same name with another type is an error and nothing changes. parameter_name is the name in the tree. A missing tree or editor data is an error; added is read back from the bag, and a parameter not found there or a failed save (for example while PIE runs) makes success false. Set its value with set_state_tree_parameter; inverse: remove_state_tree_parameter; bind it with add_state_tree_binding; per-actor values: set_state_tree_component_parameter_override.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param parameter_name - Name of the parameter to add, e.g. "Speed"; a name already in the bag, compared case-insensitively, is never added a second time.
//   @param parameter_type - Scalar type: bool, int (default), int64, float, double, name, string, text, byte; case is ignored, int32 and fstring are accepted as aliases, and an unrecognised type silently becomes a string parameter
//   @returns { tree_path, parameter_name, parameter_type, parameter_count, added, already_existed, saved, note? }
TSharedPtr<FJsonObject> HandleAddTreeParameter(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, ParamName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_name"), ParamName)) { return Missing; }
	FString TypeStr = TEXT("int");
	Params->TryGetStringField(TEXT("parameter_type"), TypeStr);

	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
	if (!ED) { return Err; }

	UE::PropertyBinding::FPropertyCreationDescriptor Desc;
	Desc.PropertyDesc = FPropertyBagPropertyDesc(FName(*ParamName), MapFriendlyType(TypeStr));

	// CreateRootProperties gives a name already in the bag a numbered suffix instead of failing, so a name that is
	// taken is settled here (FName compares case-insensitively, as the bag does): the same type is the parameter the
	// call asks for, and nothing is changed or saved; another type is an error.
	if (const FPropertyBagPropertyDesc* Existing = StateTree_FindRootParameter(ED, Desc.PropertyDesc.Name))
	{
		const bool bSameType = Existing->ValueType == Desc.PropertyDesc.ValueType
			&& Existing->ContainerTypes.IsEmpty()
			&& Existing->ValueTypeObject == Desc.PropertyDesc.ValueTypeObject;
		if (!bSameType)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("The tree already has a parameter '%s' of type %s%s, not %s; nothing was changed. Remove it with remove_state_tree_parameter or pick another name."),
				*Existing->Name.ToString(), *EnumToName(Existing->ValueType),
				Existing->ContainerTypes.IsEmpty() ? TEXT("") : TEXT(" (a container)"), *EnumToName(Desc.PropertyDesc.ValueType)));
		}
		TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
		Data->SetStringField(TEXT("parameter_name"), Existing->Name.ToString());
		Data->SetStringField(TEXT("parameter_type"), TypeStr);
		Data->SetNumberField(TEXT("parameter_count"), StateTree_RootParameterCount(ED));
		Data->SetBoolField(TEXT("added"), false);
		Data->SetBoolField(TEXT("already_existed"), true);
		Data->SetBoolField(TEXT("saved"), false);
		Data->SetStringField(TEXT("note"), TEXT("The tree already has a parameter of that name and type; nothing was changed or saved."));
		return mcp_common::MakeNoChangeReply(Data, TEXT("UPropertyBag::GetPropertyDescs of the root parameters holds that name with the same type"));
	}

	// The root parameter bag lives on the editor data, which is what the StateTree editor records before it
	// creates a parameter (Promote to Parameter), so the addition is one undo step. CreateRootProperties writes
	// the name the parameter really got back into the descriptor.
	ED->Modify();
	ED->CreateRootProperties(MakeArrayView(&Desc, 1));
	const FName AddedName = Desc.PropertyDesc.Name;
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	// The bag read back: the parameter is there under the name it got.
	const bool bAdded = StateTree_FindRootParameter(ED, AddedName) != nullptr;
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("parameter_name"), AddedName.ToString());
	Data->SetStringField(TEXT("parameter_type"), TypeStr);
	Data->SetNumberField(TEXT("parameter_count"), StateTree_RootParameterCount(ED));
	Data->SetBoolField(TEXT("added"), bAdded);
	Data->SetBoolField(TEXT("already_existed"), false);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state_tree_parameter")));
}

// ---------------------------------------------------------------------------
// get_state_tree_info
// ---------------------------------------------------------------------------
// MCP:get_state_tree_info - Read the whole structure of a StateTree asset without changing it, as it is in memory (unsaved edits included), or one state's subtree when root_state is given. states has one entry per state, depth-first with the last top-level state first, giving its type, selection behavior, task completion, parent, depth and task, enter-condition, child and transition counts; transitions has one entry per transition with from_state, its index within that state (what the transition commands take), to_state, trigger, priority, event tag, condition count, delay and enabled -- filter it by from_state for one state's transitions; parameters gives each root parameter's type, or its class, struct or enum name, and its value_type. The root_state field of the reply is the first top-level state, empty when there is none. A tree that cannot be loaded or has no editor data, or a root_state that names no state, is an error. One state's nodes: list_tasks, list_conditions, list_considerations; finding trees: list_state_trees; compile check: validate_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param root_state - Optional state name (the first match in a depth-first walk, case-insensitive): states and transitions, and their counts, then cover only that state, at depth 0, and its descendants. Omitted, the whole tree.
//   @returns { tree_path, state_count, states: [{ name, type, selection_behavior, completion, parent, depth, task_count, enter_condition_count, children, transitions }], transition_count, transitions: [{ from_state, index, to_state, trigger, priority, event_tag, condition_count, delay, delay_duration, enabled }], evaluator_count, global_task_count, binding_count, parameter_count, parameters: [{ name, type, value_type }], root_state }
TSharedPtr<FJsonObject> HandleGetStateTreeInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	// Optional subtree root, read into a bool so the catalog publishes it as optional.
	FString WalkRootName;
	const bool bHasWalkRoot = Params->TryGetStringField(TEXT("root_state"), WalkRootName) && !WalkRootName.IsEmpty();
	UStateTreeState* WalkRoot = bHasWalkRoot ? FindStateByName(ED, FName(*WalkRootName)) : nullptr;
	if (bHasWalkRoot && !WalkRoot)
	{
		return mcp_common::MakeErrorReply(FString::Printf(TEXT("root_state not found: %s"), *WalkRootName));
	}

	// One iterative depth-first walk over every state (or the root_state subtree): a states entry per state, a
	// transitions entry per transition. Each stack item carries its parent's name and its depth from the walk root.
	TArray<TSharedPtr<FJsonValue>> StatesJson;
	TArray<TSharedPtr<FJsonValue>> TransJson;
	int32 TotalStates = 0;
	int32 TotalTransitions = 0;
	{
		struct FWalkItem { UStateTreeState* State; FString ParentName; int32 Depth; };
		TArray<FWalkItem> Stack;
		if (WalkRoot)
		{
			Stack.Add({ WalkRoot, WalkRoot->Parent ? WalkRoot->Parent->Name.ToString() : FString(), 0 });
		}
		else
		{
			for (UStateTreeState* Sub : ED->SubTrees) { Stack.Add({ Sub, FString(), 0 }); }
		}
		while (Stack.Num() > 0)
		{
			const FWalkItem Item = Stack.Pop(EAllowShrinking::No);
			UStateTreeState* S = Item.State;
			if (!S) { continue; }
			++TotalStates;
			TotalTransitions += S->Transitions.Num();
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("name"), S->Name.ToString());
			Entry->SetNumberField(TEXT("transitions"), S->Transitions.Num());
			Entry->SetNumberField(TEXT("children"), S->Children.Num());
			// Task / enter-condition counts + state type / selection behavior / task completion.
			Entry->SetNumberField(TEXT("task_count"), S->Tasks.Num());
			Entry->SetNumberField(TEXT("enter_condition_count"), S->EnterConditions.Num());
			Entry->SetStringField(TEXT("type"), EnumToName(S->Type));
			Entry->SetStringField(TEXT("selection_behavior"), EnumToName(S->SelectionBehavior));
			Entry->SetStringField(TEXT("completion"), EnumToName(S->TasksCompletion));
			Entry->SetStringField(TEXT("parent"), Item.ParentName);
			Entry->SetNumberField(TEXT("depth"), Item.Depth);
			StatesJson.Add(MakeShared<FJsonValueObject>(Entry));
			for (int32 ti = 0; ti < S->Transitions.Num(); ++ti)
			{
				const FStateTreeTransition& T = S->Transitions[ti];
				TSharedPtr<FJsonObject> TransEntry = MakeShared<FJsonObject>();
				TransEntry->SetStringField(TEXT("from_state"), S->Name.ToString());
				TransEntry->SetNumberField(TEXT("index"), ti);
				TransEntry->SetStringField(TEXT("to_state"), T.State.Name.ToString());
				TransEntry->SetStringField(TEXT("trigger"), EnumToName(T.Trigger));
				TransEntry->SetStringField(TEXT("priority"), EnumToName(T.Priority));
				TransEntry->SetStringField(TEXT("event_tag"),
					T.RequiredEvent.Tag.IsValid() ? T.RequiredEvent.Tag.GetTagName().ToString() : TEXT(""));
				TransEntry->SetNumberField(TEXT("condition_count"), T.Conditions.Num());
				TransEntry->SetBoolField(TEXT("delay"), T.bDelayTransition);
				TransEntry->SetNumberField(TEXT("delay_duration"), T.DelayDuration);
				TransEntry->SetBoolField(TEXT("enabled"), T.bTransitionEnabled);
				TransJson.Add(MakeShared<FJsonValueObject>(TransEntry));
			}
			for (int32 i = S->Children.Num() - 1; i >= 0; --i)
			{
				Stack.Add({ S->Children[i], S->Name.ToString(), Item.Depth + 1 });
			}
		}
	}

	// Parameters — public const getter returns FInstancedPropertyBag&. To
	// enumerate the descriptors, we need to fetch the underlying UPropertyBag
	// (the USTRUCT that holds the property layout) and call GetPropertyDescs
	// on THAT. Each FPropertyBagPropertyDesc has Name + ValueType +
	// ValueTypeObject (the optional class for object/class/struct types).
	TArray<TSharedPtr<FJsonValue>> ParamsJson;
	if (const UPropertyBag* BagStruct = ED->GetRootParametersPropertyBag().GetPropertyBagStruct())
	{
		for (const FPropertyBagPropertyDesc& Desc : BagStruct->GetPropertyDescs())
		{
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("name"), Desc.Name.ToString());
			// Best-effort type name: prefer the value-type enum's name, then
			// fall back to the ValueTypeObject's class name for object types.
			FString TypeName = StaticEnum<EPropertyBagPropertyType>() ?
				StaticEnum<EPropertyBagPropertyType>()->GetNameStringByValue((int64)Desc.ValueType) :
				TEXT("Unknown");
			if (Desc.ValueTypeObject)
			{
				TypeName = Desc.ValueTypeObject->GetName();
			}
			Entry->SetStringField(TEXT("type"), TypeName);
			// The bag kind itself (e.g. EPropertyBagPropertyType::Object), which type replaces by the class,
			// struct or enum name when the parameter has one.
			Entry->SetStringField(TEXT("value_type"), UEnum::GetValueAsString(Desc.ValueType));
			ParamsJson.Add(MakeShared<FJsonValueObject>(Entry));
		}
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("state_count"), TotalStates);
	Data->SetArrayField(TEXT("states"), StatesJson);
	Data->SetArrayField(TEXT("transitions"), TransJson);
	Data->SetNumberField(TEXT("transition_count"), TotalTransitions);
	Data->SetNumberField(TEXT("evaluator_count"), ED->Evaluators.Num());
	Data->SetNumberField(TEXT("global_task_count"), ED->GlobalTasks.Num());
	Data->SetNumberField(TEXT("binding_count"),
		ED->GetPropertyEditorBindings() ? ED->GetPropertyEditorBindings()->GetBindings().Num() : 0);
	Data->SetNumberField(TEXT("parameter_count"), ParamsJson.Num());
	Data->SetArrayField(TEXT("parameters"), ParamsJson);
	Data->SetStringField(TEXT("root_state"),
		ED->SubTrees.Num() > 0 ? ED->SubTrees[0]->Name.ToString() : TEXT(""));
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// Task / condition node authoring + state type/selection + compile
// ---------------------------------------------------------------------------

// MCP:add_state_task - Append a task node, of the struct named by task_struct with its default values, to the Tasks of one state of a StateTree asset, in one undo step, then save the asset without compiling it. Use it for work that runs while that state is active; for a task that runs as long as the whole tree runs use add_state_tree_global_task. Each call appends another node, so a repeat call stacks a duplicate task. A missing tree, editor data or state, or a struct that is not found or does not derive from FStateTreeTaskBase, is an error before anything changes; a failed save (for example while PIE runs) makes success false with the change only in memory. Struct names: list_task_types; make the state first with add_state; set a field: set_task_property; list: list_tasks; inverse: remove_task; check the tree with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state that gets the task, as get_state_tree_info lists it; the first state with that name in a depth-first walk is used.
//   @param task_struct - Task struct name or /Script path, as list_task_types returns it; must derive from StateTreeTaskBase (e.g. "StateTreeDebugTextTask"); a leading F is optional.
//   @returns { tree_path, state_name, task_struct, task_count, added, saved }
TSharedPtr<FJsonObject> HandleAddStateTask(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TaskStruct;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("task_struct"), TaskStruct)) { return Missing; }
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	UScriptStruct* TaskType = StateTree_ResolveNodeStruct(TaskStruct, FStateTreeTaskBase::StaticStruct(),
		FString::Printf(TEXT("Task struct not found: %s"), *TaskStruct), Err);
	if (!TaskType) { return Err; }

	// The state owns Tasks: recorded before the append, so the call is one undo step.
	State->Modify();
	const bool bAdded = StateTree_AppendNode(State->Tasks, ED, TaskType);
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("task_struct"), TaskType->GetName());
	Data->SetNumberField(TEXT("task_count"), State->Tasks.Num());
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state_task")));
}

// MCP:add_state_enter_condition - Append a new enter-condition node, of the struct named by condition_struct and with that struct's default values, to the EnterConditions of one state of a StateTree asset, in one undo step, then save the asset without compiling it. Each call appends another node, so repeating it stacks a duplicate condition. A missing tree, editor data, state or struct, or a struct that does not derive from FStateTreeConditionBase, is an error before anything changes; a failed save (for example while PIE runs) makes success false with the change only in memory. Struct names: list_condition_types; list them: list_conditions; set a field: set_condition_property; inverse: remove_state_enter_condition; a condition on a transition: add_state_transition_condition; check the result with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that gets the condition; the first state with that name in a depth-first walk of the hierarchy is used
//   @param condition_struct - Condition struct name or /Script path; must derive from StateTreeConditionBase (e.g. "StateTreeRandomCondition"); a leading F is optional
//   @returns { tree_path, state_name, condition_struct, enter_condition_count, added, saved }
TSharedPtr<FJsonObject> HandleAddStateEnterCondition(
	const TSharedPtr<FJsonObject>& Params)
{
	FString CondStruct;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("condition_struct"), CondStruct)) { return Missing; }
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	UScriptStruct* CondType = StateTree_ResolveNodeStruct(CondStruct, FStateTreeConditionBase::StaticStruct(),
		FString::Printf(TEXT("Condition struct not found: %s"), *CondStruct), Err);
	if (!CondType) { return Err; }

	// The state owns EnterConditions: recorded before the append, so the call is one undo step.
	State->Modify();
	const bool bAdded = StateTree_AppendNode(State->EnterConditions, ED, CondType);
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("condition_struct"), CondType->GetName());
	Data->SetNumberField(TEXT("enter_condition_count"), State->EnterConditions.Num());
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state_enter_condition")));
}

// MCP:set_state_type - Set the type of one state of a StateTree asset (EStateTreeStateType: State, Group, Linked, LinkedAsset or Subtree), in one undo step, then save the asset without compiling it; with linked_asset_path it also points a LinkedAsset state at another StateTree. The state is the first one named state_name in a depth-first walk of the hierarchy. Without linked_asset_path only the type is written: the follow-up the StateTree details panel applies (clearing a group's tasks, resetting a link) does not run. With it, the engine setter UStateTreeState::SetLinkedStateAsset runs: it clears the state's tasks, takes the parameter layout of the linked tree and sets SelectionBehavior to TryEnterState, and the call always writes and saves; set is read back (a LinkedAsset state running that tree) and changed says whether the type or linked tree differed before. A state that already has that type, with no linked_asset_path, changes and saves nothing (changed false, saved false). An unknown type name, a missing tree or state, a linked_asset_path with another state_type, or a linked tree that does not load is an error before anything changes; a failed save makes success false. Read back with get_state_tree_info; selection: set_state_selection_behavior.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state to change; the command fails without it.
//   @param state_type - Enum value name: State, Group, Linked, LinkedAsset or Subtree (an EStateTreeStateType:: prefix is accepted).
//   @param linked_asset_path - Optional asset path of the UStateTree a LinkedAsset state runs, e.g. "/Game/AI/ST_Sub"; only with state_type LinkedAsset.
//   @returns { tree_path, state_name, state_type, linked_asset (the state's linked tree, empty when none), set, changed, saved, note? }
TSharedPtr<FJsonObject> HandleSetStateType(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TypeStr;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("state_type"), TypeStr)) { return Missing; }
	// Optional, read into a bool so the catalog publishes it as optional.
	FString LinkedAssetPath;
	const bool bHasLinkedAsset = Params->TryGetStringField(TEXT("linked_asset_path"), LinkedAssetPath) && !LinkedAssetPath.IsEmpty();
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	EStateTreeStateType NewType = EStateTreeStateType::State;
	if (!ResolveEnumByName(TypeStr, NewType))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Unknown state_type: %s (expected State|Group|Linked|LinkedAsset|Subtree)"), *TypeStr));
	}
	const auto LinkedAssetText = [State]() { return State->LinkedAsset ? State->LinkedAsset->GetPathName() : FString(); };

	if (bHasLinkedAsset)
	{
		if (NewType != EStateTreeStateType::LinkedAsset)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("linked_asset_path needs state_type LinkedAsset (got %s); nothing was changed"), *EnumToName(NewType)));
		}
		// Resolve the link target first: an honest error beats a half-applied state.
		UStateTree* LinkTarget = LoadObject<UStateTree>(nullptr, *LinkedAssetPath);
		if (!LinkTarget)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("Cannot load linked target state tree: %s; nothing was changed"), *LinkedAssetPath));
		}
		// Read before the write: whether the state was anything but a LinkedAsset state running that tree.
		const bool bLinkChanged = State->Type != EStateTreeStateType::LinkedAsset || State->LinkedAsset != LinkTarget;
		State->Modify();
		// SetLinkedStateAsset begins with check(Type == EStateTreeStateType::LinkedAsset), so the type MUST be set
		// first or the engine asserts. The setter does the rest (assign LinkedAsset, reset Tasks, fix the parameter
		// layout, mark dirty).
		State->Type = EStateTreeStateType::LinkedAsset;
		State->SetLinkedStateAsset(LinkTarget);
		FString LinkSaveError;
		const bool bLinkSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, LinkSaveError);

		// The state read back: a LinkedAsset state that runs the requested tree.
		const bool bLinked = State->Type == EStateTreeStateType::LinkedAsset && State->LinkedAsset == LinkTarget;
		TSharedPtr<FJsonObject> LinkData = StateTree_NewStateData(Tree, State);
		LinkData->SetStringField(TEXT("state_type"), EnumToName(State->Type));
		LinkData->SetStringField(TEXT("linked_asset"), LinkedAssetText());
		LinkData->SetBoolField(TEXT("set"), bLinked);
		LinkData->SetBoolField(TEXT("changed"), bLinkChanged);
		const bool bLinkOk = bLinked && bLinkSaved;
		mcp_common::AddSaveOutcome(LinkData, bLinkSaved, LinkSaveError);
		return mcp_common::MakeOutcomeReply(LinkData, bLinkOk, bLinkOk ? FString() : mcp_common::SavedOutcomeError(TEXT("set_state_type")));
	}

	// A state that already has the type is written and saved no further.
	const bool bChanged = State->Type != NewType;
	bool bSaved = false;
	FString SaveError;
	if (bChanged)
	{
		// The state is recorded before the write, as the StateTree editor's details panel does, so the change is
		// one undo step.
		State->Modify();
		State->Type = NewType;
		bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);
	}

	// The state read back: it has the requested type; a change must also have reached disk.
	const bool bSet = State->Type == NewType;
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("linked_asset"), LinkedAssetText());
	Data->SetStringField(TEXT("state_type"), EnumToName(State->Type));
	Data->SetBoolField(TEXT("set"), bSet);
	Data->SetBoolField(TEXT("changed"), bChanged);
	if (bChanged)
	{
		mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	}
	else
	{
		Data->SetBoolField(TEXT("saved"), false);
		Data->SetStringField(TEXT("note"), TEXT("The state already has that type; nothing changed and nothing was saved."));
	}
	const bool bOk = bSet && (!bChanged || bSaved);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("set_state_type")));
}

// MCP:set_state_selection_behavior - Set how one state of a StateTree asset is entered when the tree selects it (UStateTreeState SelectionBehavior: enter it, try its children in order, at random or by utility, or follow its transitions), in one undo step, then save the asset without compiling it. A state that already has that behavior changes and saves nothing (changed false, saved false). An unknown behavior name, a missing tree or a missing state is an error before anything changes; a failed save (for example while PIE runs) makes success false with the change only in memory. The utility behaviors score the children through their considerations (add_consideration). Other state settings: set_state_type (its linked_asset_path links another tree), set_state_completion_type; read back with get_state_tree_info; check the tree with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state to change; the first state with that name in a depth-first walk of the hierarchy is used
//   @param selection_behavior - One of None | TryEnterState | TrySelectChildrenInOrder | TrySelectChildrenAtRandom | TrySelectChildrenWithHighestUtility | TrySelectChildrenAtRandomWeightedByUtility | TryFollowTransitions; an EStateTreeStateSelectionBehavior:: prefix is accepted
//   @returns { tree_path, state_name, selection_behavior, set, changed, saved, note? }
TSharedPtr<FJsonObject> HandleSetStateSelectionBehavior(
	const TSharedPtr<FJsonObject>& Params)
{
	FString BehaviorStr;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("selection_behavior"), BehaviorStr)) { return Missing; }
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	EStateTreeStateSelectionBehavior NewBehavior = EStateTreeStateSelectionBehavior::TrySelectChildrenInOrder;
	if (!ResolveEnumByName(BehaviorStr, NewBehavior))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Unknown selection_behavior: %s"), *BehaviorStr));
	}
	// A state that already has the behavior is written and saved no further.
	const bool bChanged = State->SelectionBehavior != NewBehavior;
	bool bSaved = false;
	FString SaveError;
	if (bChanged)
	{
		// The state is recorded before the write, as the StateTree editor's details panel does, so the change is
		// one undo step.
		State->Modify();
		State->SelectionBehavior = NewBehavior;
		bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);
	}

	// The state read back: it has the requested behavior; a change must also have reached disk.
	const bool bSet = State->SelectionBehavior == NewBehavior;
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("selection_behavior"), EnumToName(State->SelectionBehavior));
	Data->SetBoolField(TEXT("set"), bSet);
	Data->SetBoolField(TEXT("changed"), bChanged);
	if (bChanged)
	{
		mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	}
	else
	{
		Data->SetBoolField(TEXT("saved"), false);
		Data->SetStringField(TEXT("note"), TEXT("The state already has that selection behavior; nothing changed and nothing was saved."));
	}
	const bool bOk = bSet && (!bChanged || bSaved);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("set_state_selection_behavior")));
}

// MCP:compile_state_tree - Validate and compile a StateTree asset through the StateTree editing subsystem (the editor's Compile button), then save it to disk, and report compiled with the error and warning counts of the compiler log. Use it after authoring with add_state, add_state_task, add_state_transition or set_task_property, which mostly save without compiling; to check a tree without saving it use validate_state_tree, which also returns the messages themselves. The asset is saved even when compilation fails, so compiled false with error_count above 0 still has success true; success is false only when the save fails (for example while PIE runs). A tree that does not load or has no editor data is an error and nothing is compiled. Repeating the call compiles and saves again.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @returns { tree_path, compiled, error_count, warning_count, message_count, saved }
TSharedPtr<FJsonObject> HandleCompileStateTree(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	if (!StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err))
	{
		return Err;
	}

	// Validate (schema fix-up safety net) then compile, mirroring the editor flow.
	UStateTreeEditingSubsystem::ValidateStateTree(Tree);
	FStateTreeCompilerLog Log;
	const bool bCompiled = UStateTreeEditingSubsystem::CompileStateTree(Tree, Log);

	int32 Errors = 0, Warnings = 0;
	const TArray<TSharedRef<FTokenizedMessage>> Msgs = Log.ToTokenizedMessages();
	for (const TSharedRef<FTokenizedMessage>& M : Msgs)
	{
		switch (M->GetSeverity())
		{
			case EMessageSeverity::Error:              ++Errors; break;
			case EMessageSeverity::PerformanceWarning:
			case EMessageSeverity::Warning:            ++Warnings; break;
			default: break;
		}
	}
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree);

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetBoolField(TEXT("compiled"), bCompiled);
	Data->SetNumberField(TEXT("error_count"), Errors);
	Data->SetNumberField(TEXT("warning_count"), Warnings);
	Data->SetNumberField(TEXT("message_count"), Msgs.Num());
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("compile_state_tree"));
}

// ---------------------------------------------------------------------------
// Transition conditions + global tasks + transition properties
// ---------------------------------------------------------------------------

// MCP:add_state_transition_condition - Append a new condition node, of the struct named by condition_struct and with that struct's default values, to the Conditions of one transition of a state of a StateTree asset, then save the asset without compiling it; there is no undo step. The transition is addressed by state_name and transition_index, its 0-based position in that state's list as get_state_tree_info reports it (transitions[].index). Each call appends another node. A missing tree or state, a missing or out-of-range transition_index, or a struct that does not derive from FStateTreeConditionBase is an error before anything changes; a failed save (for example while PIE runs) makes success false with the change only in memory. Struct names: list_condition_types; set a field: set_condition_property with target_kind "transition"; inverse: remove_state_transition_condition; a condition for entering a state: add_state_enter_condition.
//   @renamed-from add_transition_condition
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state owning the transition; the first state with that name in a depth-first walk of the hierarchy is used
//   @param transition_index - 0-based index of the transition within that state (the index field of get_state_tree_info transitions); required
//   @param condition_struct - Condition struct name or /Script path; must derive from StateTreeConditionBase (e.g. "StateTreeRandomCondition")
//   @returns { tree_path, state_name, transition_index, condition_struct, condition_count, added, saved }
TSharedPtr<FJsonObject> HandleAddTransitionCondition(
	const TSharedPtr<FJsonObject>& Params)
{
	FString CondStruct;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("condition_struct"), CondStruct)) { return Missing; }
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }
	int32 Ti = -1;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredNumber(Params, TEXT("transition_index"), Ti)) { return Missing; }
	if (!State->Transitions.IsValidIndex(Ti))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Invalid transition_index %d (state has %d transitions)"), Ti, State->Transitions.Num()));
	}
	UScriptStruct* CondType = StateTree_ResolveNodeStruct(CondStruct, FStateTreeConditionBase::StaticStruct(),
		FString::Printf(TEXT("Condition struct not found: %s"), *CondStruct), Err);
	if (!CondType) { return Err; }

	FStateTreeTransition& T = State->Transitions[Ti];
	const bool bAdded = StateTree_AppendNode(T.Conditions, ED, CondType);
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("transition_index"), Ti);
	Data->SetStringField(TEXT("condition_struct"), CondType->GetName());
	Data->SetNumberField(TEXT("condition_count"), T.Conditions.Num());
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state_transition_condition")));
}

// MCP:add_state_tree_global_task - Append a global task node, of the task struct named by task_struct with its default values, to a StateTree asset, then save the asset without compiling it; there is no undo step. Global tasks belong to the tree, not to a state, and run for as long as the tree runs: for a task that runs only while one state is active use add_state_task instead. Each call appends another node, so repeating it stacks a duplicate task. A tree that does not load or has no editor data, a struct that is not found, or one that does not derive from FStateTreeTaskBase is an error before anything changes; a failed save (for example while PIE runs) makes success false with the task only in memory. Struct names: list_task_types; list them: list_state_tree_global_tasks; set a field: set_state_tree_global_task_property; inverse: remove_state_tree_global_task; check the result with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param task_struct - Task struct name as list_task_types returns it, or its /Script path; a leading F is optional; must derive from FStateTreeTaskBase (e.g. "StateTreeDebugTextTask").
//   @returns { tree_path, task_struct, global_task_count, added, saved }
TSharedPtr<FJsonObject> HandleAddStateTreeGlobalTask(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, TaskStruct;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("task_struct"), TaskStruct)) { return Missing; }
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
	if (!ED) { return Err; }
	UScriptStruct* TaskType = StateTree_ResolveNodeStruct(TaskStruct, FStateTreeTaskBase::StaticStruct(),
		FString::Printf(TEXT("Task struct not found: %s"), *TaskStruct), Err);
	if (!TaskType) { return Err; }

	const bool bAdded = StateTree_AppendNode(ED->GlobalTasks, ED, TaskType);
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("task_struct"), TaskType->GetName());
	Data->SetNumberField(TEXT("global_task_count"), ED->GlobalTasks.Num());
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_state_tree_global_task")));
}

// ---------------------------------------------------------------------------
// add_state_tree_binding
// ---------------------------------------------------------------------------
// MCP:add_state_tree_binding - Bind a UStateTree root parameter (source) to a target node's input property (target), so the node reads the parameter at runtime.  The target defaults to a state Task, but target_kind selects any FStateTreeEditorNode list: enter_condition/consideration (on the state) or global_task/evaluator (on the tree) — the binding anchor (FStateTreeEditorNode::ID) is identical for every kind. Authors an FStateTreePropertyPathBinding in the editor data's property bindings (idempotent per target path — re-binding the same target replaces it); validate it resolves with compile_state_tree.
//   @param tree_path - Asset path to the UStateTree.
//   @param state_name - Name of the state owning the target node (required for target_kind task|enter_condition|consideration; ignored for global_task|evaluator, which live on the tree).
//   @param target_kind - Which node list holds the target: "task" (default) | "enter_condition" | "consideration" | "global_task" | "evaluator".
//   @param target_index - Optional index into the selected node list (default 0).
//   @param target_property - Name of the target node's input property to bind (the binding target), e.g. "BindableText".
//   @param source_parameter - Name of the root parameter to bind from (the binding source; add it with add_state_tree_parameter first).
//   @returns { tree_path: string, state_name: string?, target_kind: string, target_index: int, target_property: string, source_parameter: string, source_struct_id: string, target_struct_id: string, bound: bool, binding_count: int, saved: bool }
TSharedPtr<FJsonObject> HandleAddStateTreeBinding(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TargetProperty, SourceParameter;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_property"), TargetProperty)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("source_parameter"), SourceParameter)) { return Missing; }

	// The target defaults to a state Task, but target_kind selects any
	// FStateTreeEditorNode list — state-scoped (enter_condition/consideration) or tree-scoped
	// (global_task/evaluator). The binding anchor (FStateTreeEditorNode::ID) is identical for all.
	FString TargetKind = TEXT("task");
	Params->TryGetStringField(TEXT("target_kind"), TargetKind);
	TargetKind = TargetKind.TrimStartAndEnd().ToLower();

	int32 TargetIndex = 0;
	{ double D = 0.0; if (Params->TryGetNumberField(TEXT("target_index"), D)) { TargetIndex = static_cast<int32>(D); } }

	const bool bStateScoped =
		(TargetKind == TEXT("task") || TargetKind == TEXT("enter_condition") || TargetKind == TEXT("consideration"));
	const bool bTreeScoped =
		(TargetKind == TEXT("global_task") || TargetKind == TEXT("evaluator"));

	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; UStateTreeState* State = nullptr;
	TSharedPtr<FJsonObject> Err;
	if (bStateScoped)
	{
		State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
		if (!State) { return Err; }
	}
	else if (bTreeScoped)
	{
		// Tree-scoped: no owning state — load tree + editor data directly.
		ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
		if (!ED) { return Err; }
	}
	else
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Unsupported target_kind '%s' (use task|enter_condition|consideration|global_task|evaluator)"), *TargetKind));
	}

	// Select the FStateTreeEditorNode list the target lives in.
	TArray<FStateTreeEditorNode>* Nodes = nullptr;
	const TCHAR* NodeListLabel = TEXT("");
	if (TargetKind == TEXT("task"))                 { Nodes = &State->Tasks;           NodeListLabel = TEXT("Tasks"); }
	else if (TargetKind == TEXT("enter_condition")) { Nodes = &State->EnterConditions; NodeListLabel = TEXT("EnterConditions"); }
	else if (TargetKind == TEXT("consideration"))   { Nodes = &State->Considerations;  NodeListLabel = TEXT("Considerations"); }
	else if (TargetKind == TEXT("global_task"))     { Nodes = &ED->GlobalTasks;        NodeListLabel = TEXT("GlobalTasks"); }
	else /* evaluator */                            { Nodes = &ED->Evaluators;         NodeListLabel = TEXT("Evaluators"); }

	if (!Nodes->IsValidIndex(TargetIndex))
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Invalid target_index %d (%s list has %d nodes)"),
			TargetIndex, NodeListLabel, Nodes->Num()));
	}

	const FStateTreeEditorNode& TargetNode = (*Nodes)[TargetIndex];
	const FGuid TargetID = TargetNode.ID;
	if (!TargetID.IsValid())
	{
		return mcp_common::MakeErrorReply(TEXT("Target node has no valid binding ID"));
	}

	// Source = the tree root parameters; validate the named parameter exists (else the binding won't resolve).
	const FGuid SourceID = ED->GetRootParametersGuid();
	if (!StateTree_FindRootParameter(ED, FName(*SourceParameter)))
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Root parameter '%s' not found; add it with add_state_tree_parameter first"), *SourceParameter));
	}

	FStateTreeEditorPropertyBindings* Bindings = ED->GetPropertyEditorBindings();
	if (!Bindings)
	{
		return mcp_common::MakeErrorReply(TEXT("State tree editor data has no property bindings"));
	}

	// Build the source/target property paths (same construction the engine uses internally).
	FPropertyBindingPath SourcePath;
	SourcePath.FromString(SourceParameter);
	SourcePath.SetStructID(SourceID);
	FPropertyBindingPath TargetPath;
	TargetPath.FromString(TargetProperty);
	TargetPath.SetStructID(TargetID);

	// AddStateTreeBinding removes any existing binding on the target path first -> idempotent.
	Bindings->AddStateTreeBinding(FStateTreePropertyPathBinding(SourcePath, TargetPath, /*bInIsOutputBinding=*/false));

	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree);

	// Read back: confirm a binding for this target struct + property exists in the collection.
	bool bBound = false;
	for (const FStateTreePropertyPathBinding& B : Bindings->GetBindings())
	{
		if (B.GetTargetPath().GetStructID() == TargetID && B.GetTargetPath().ToString() == TargetProperty)
		{
			bBound = true;
			break;
		}
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	if (State) { Data->SetStringField(TEXT("state_name"), State->Name.ToString()); }
	Data->SetStringField(TEXT("target_kind"), TargetKind);
	Data->SetNumberField(TEXT("target_index"), TargetIndex);
	Data->SetStringField(TEXT("target_property"), TargetProperty);
	Data->SetStringField(TEXT("source_parameter"), SourceParameter);
	Data->SetStringField(TEXT("source_struct_id"), SourceID.ToString());
	Data->SetStringField(TEXT("target_struct_id"), TargetID.ToString());
	Data->SetBoolField(TEXT("bound"), bBound);
	Data->SetNumberField(TEXT("binding_count"), Bindings->GetBindings().Num());
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("add_state_tree_binding"));
}

// ---------------------------------------------------------------------------
// State completion aggregation + linked-asset states + evaluators
// ---------------------------------------------------------------------------

// MCP:set_state_completion_type - Set when a state of a StateTree asset counts as completed from its tasks (UStateTreeState TasksCompletion): All waits for every task, Any (the engine default) for the first one; it is not a success or failure result. One undo step, then the asset is saved without compiling it. It always writes and saves, even when the state already has that value; set is read back from the state. An unknown completion_type, a missing tree or editor data, or a missing state is an error before anything changes; a failed save (for example while PIE runs) makes success false with the change only in memory. The tasks it aggregates: list_tasks, add_state_task; other state settings: set_state_type, set_state_selection_behavior; read back with get_state_tree_info (states[] task completion); check the tree with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state, as get_state_tree_info lists it; the first state with that name in a depth-first walk is used.
//   @param completion_type - "All" or "Any" (case-insensitive; the engine default for a new state is Any).
//   @returns { tree_path, state_name, completion_type, set, saved }
TSharedPtr<FJsonObject> HandleSetStateCompletionType(
	const TSharedPtr<FJsonObject>& Params)
{
	FString CompletionStr;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("completion_type"), CompletionStr)) { return Missing; }
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	// EStateTreeTaskCompletionType is a reflected UENUM {All, Any}; resolve by name
	// (case-insensitive) so the caller can pass "all"/"any" or "All"/"Any".
	EStateTreeTaskCompletionType NewValue = EStateTreeTaskCompletionType::Any;
	if (!ResolveEnumByName(CompletionStr, NewValue))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Unknown completion_type: %s (expected All|Any)"), *CompletionStr));
	}

	State->Modify();
	State->TasksCompletion = NewValue;
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	// The state read back: it holds the requested completion type.
	const bool bSet = State->TasksCompletion == NewValue;
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("completion_type"), EnumToName(State->TasksCompletion));
	Data->SetBoolField(TEXT("set"), bSet);
	const bool bOk = bSet && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("set_state_completion_type")));
}

// MCP:add_evaluator - Attach an evaluator node (by struct name, via reflection) to a UStateTree; evaluators are TREE-scoped (they live on UStateTreeEditorData::Evaluators, not on a state) and tick for the whole tree, so this command takes no state_name.  Idempotent: an evaluator of the same struct already present is not appended again.
//   @param tree_path - Asset path to the UStateTree.
//   @param evaluator_class - Evaluator struct name or /Script path; must derive from StateTreeEvaluatorBase (e.g. "TestEval_A" from the StateTree test suite, or any project/plugin evaluator struct).
//   @returns { tree_path, evaluator_class, evaluator_count, already_existed, added, saved }
TSharedPtr<FJsonObject> HandleAddStateEvaluator(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, EvaluatorClass;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("evaluator_class"), EvaluatorClass)) { return Missing; }
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData; call create_state_tree first"), Tree, Err);
	if (!ED) { return Err; }
	UScriptStruct* EvalType = StateTree_ResolveNodeStruct(EvaluatorClass, FStateTreeEvaluatorBase::StaticStruct(),
		FString::Printf(TEXT("Evaluator struct not found: %s"), *EvaluatorClass), Err);
	if (!EvalType) { return Err; }

	// Idempotency: evaluators are appended (no dedup in the engine), so scan the
	// existing tree-scoped list for the same struct before adding another. A hit is the no-op success: the list was
	// read and already holds an evaluator of that struct.
	for (const FStateTreeEditorNode& Existing : ED->Evaluators)
	{
		if (Existing.Node.GetScriptStruct() == EvalType)
		{
			TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
			Data->SetStringField(TEXT("evaluator_class"), EvalType->GetName());
			Data->SetNumberField(TEXT("evaluator_count"), ED->Evaluators.Num());
			Data->SetBoolField(TEXT("already_existed"), true);
			Data->SetBoolField(TEXT("added"), false);
			Data->SetBoolField(TEXT("saved"), false);
			return mcp_common::MakeNoChangeReply(Data, TEXT("UStateTreeEditorData::Evaluators holds a node of that struct"));
		}
	}

	// Tree-scoped append, mirroring add_state_tree_global_task but on Evaluators.
	// Outer is the editor data (ED), not a state.
	const bool bAdded = StateTree_AppendNode(ED->Evaluators, ED, EvalType);
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("evaluator_class"), EvalType->GetName());
	Data->SetNumberField(TEXT("evaluator_count"), ED->Evaluators.Num());
	Data->SetBoolField(TEXT("already_existed"), false);
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_evaluator")));
}
// =========================================================================
// StateTree read / list / remove
//
// The read-side and destructive-side counterparts of the authoring commands above.
// Idempotent, honest about headless limits, one canonical path per operation.
//
// Engine source:
//   - UStateTreeEditorData: Evaluators, GlobalTasks, SubTrees
//     (StateTreeEditorData.h)
//   - UStateTreeState: EnterConditions, Tasks, Considerations, Transitions,
//     Children (StateTreeState.h)
//   - FStateTreeTransition.Conditions (StateTreeState.h)
//
// All list_* are pure reads (idempotent, headless-clean). All remove_*
// mutate EditorData (via Modify() + RemoveAt) + SaveAssetPackage, and are
// idempotent at the index-out-of-range boundary (return removed:false,
// index:X, was_present:false) so re-runs are no-ops.

// ---------------------------------------------------------------------------
// list_state_trees — enumerate UStateTree assets under a content path
// ---------------------------------------------------------------------------
// MCP:list_state_trees - List the StateTree assets (subclasses included) in a content folder and all its subfolders, from the Asset Registry, without loading or changing them: per tree its object path, asset name and class, sorted by path and paged with offset/limit. A folder with no trees, or one that does not exist, gives count 0 rather than an error. Use it to find the tree_path every other StateTree tool takes; then read one tree's states, transitions and parameters with get_state_tree_info, or create a new one with create_state_tree; the tree a placed component runs: get_component_state_tree_path.
//   @param package_path - Content folder to search, recursively, as a long package path with no trailing slash, e.g. "/Game/AI" (default "/Game"); a plugin's content lives under its mount point, e.g. "/MyPlugin".
//   @param offset [integer] - Index of the first entry returned, counted from 0 (default 0). Read the next page at the reply's next_offset.
//   @param limit [integer] - Most entries returned per call, 1..1000 (default 100).
//   @returns { package_path, count (entries in this page), trees: [{ path, name, class }], total: int, offset: int, limit: int, returned: int, truncated: bool, next_offset: int|null }
TSharedPtr<FJsonObject> HandleListStateTrees(
	const TSharedPtr<FJsonObject>& Params)
{
	FString Root = TEXT("/Game");
	Params->TryGetStringField(TEXT("package_path"), Root);

	// Every UStateTree asset (subclasses included) anywhere below Root.
	FARFilter TreeQuery;
	TreeQuery.PackagePaths.Add(FName(*Root));
	TreeQuery.ClassPaths.Add(UStateTree::StaticClass()->GetClassPathName());
	TreeQuery.bRecursivePaths = true;
	TreeQuery.bRecursiveClasses = true;

	IAssetRegistry& Registry = mcp_common::AssetRegistry();
	TArray<FAssetData> Found;
	Registry.GetAssets(TreeQuery, Found);

	TArray<TSharedPtr<FJsonValue>> Trees;
	Trees.Reserve(Found.Num());
	for (const FAssetData& Asset : Found)
	{
		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("path"), Asset.GetObjectPathString());
		Entry->SetStringField(TEXT("name"), Asset.AssetName.ToString());
		Entry->SetStringField(TEXT("class"), Asset.AssetClassPath.ToString());
		Trees.Add(MakeShared<FJsonValueObject>(Entry));
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("package_path"), Root);
	mcp_common::SortJsonItems(Trees, TEXT("path"));
	mcp_common::ApplyListPage(Trees, mcp_common::ReadListPage(Params), Data);
	Data->SetNumberField(TEXT("count"), Trees.Num());
	Data->SetArrayField(TEXT("trees"), Trees);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// list_tasks — tasks of a single state
// ---------------------------------------------------------------------------
// MCP:list_tasks - List the tasks of one state of a StateTree asset without changing it, as they are in memory (unsaved edits included): count and, per task in array order, its index, class (the task struct name) and instance_id (the node GUID). A state with no tasks gives count 0 and an empty list; a missing tree, editor data or state is an error. index is what get_task_info, get_task_property, set_task_property and remove_task take; add a task with add_state_task. Tree-scoped tasks are not here: list_state_tree_global_tasks; other node lists of a state: list_conditions, list_considerations; every state with its counts at once: get_state_tree_info.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state, as get_state_tree_info lists it; the first state with that name in a depth-first walk is used.
//   @returns { tree_path, state_name, count, tasks: [{ index, class, instance_id }] }
TSharedPtr<FJsonObject> HandleListTasks(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("count"),      State->Tasks.Num());
	Data->SetArrayField (TEXT("tasks"),      StateTree_NodeListToJson(State->Tasks));
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// list_evaluators — tree-scoped evaluators
// ---------------------------------------------------------------------------
// MCP:list_evaluators - List the evaluators of a StateTree asset without changing it, as they are in memory (unsaved edits included): count and, per evaluator in array order, its index, class (the evaluator struct name) and instance_id (the node GUID). Evaluators belong to the tree, not to a state, so no state is named; a tree without any gives count 0 and an empty list. A tree that does not load or has no editor data is an error. index is what get_evaluator_info, get_evaluator_property, set_evaluator_property and remove_evaluator take; add one with add_evaluator; the evaluator struct types that exist: list_evaluator_types; tree-scoped tasks: list_state_tree_global_tasks.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @returns { tree_path, count, evaluators: [{ index, class, instance_id }] }
TSharedPtr<FJsonObject> HandleListEvaluators(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("count"),      ED->Evaluators.Num());
	Data->SetArrayField (TEXT("evaluators"), StateTree_NodeListToJson(ED->Evaluators));
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// list_conditions — enter conditions + transition conditions
// ---------------------------------------------------------------------------
// MCP:list_conditions - List the enter conditions of a state. (Transition-level conditions are counted by get_state_tree_info, transitions[].condition_count; a full per-transition dump is not available yet.)
//   @param tree_path - Asset path to the UStateTree.
//   @param state_name [string!] - Name of the state.
//   @returns { tree_path, state_name, count, conditions: [{ index, class, instance_id }] }
TSharedPtr<FJsonObject> HandleListConditions(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("count"),      State->EnterConditions.Num());
	Data->SetArrayField (TEXT("conditions"), StateTree_NodeListToJson(State->EnterConditions));
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// list_state_tree_global_tasks — tree-scoped global tasks
// ---------------------------------------------------------------------------
// MCP:list_state_tree_global_tasks - List the global tasks of a StateTree asset (tasks that run for the whole tree, not one state) without changing it. Returns count and global_tasks [{index, class, instance_id}]; index is what set_state_tree_global_task_property and remove_state_tree_global_task take.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @returns { tree_path, count, global_tasks: [{ index, class, instance_id }] }
TSharedPtr<FJsonObject> HandleListGlobalTasks(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("count"),        ED->GlobalTasks.Num());
	Data->SetArrayField (TEXT("global_tasks"), StateTree_NodeListToJson(ED->GlobalTasks));
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// list_state_tree_bindings — parameter bindings on this tree
// ---------------------------------------------------------------------------
// MCP:list_state_tree_bindings - List the property bindings stored in the editor data of a StateTree asset, without changing it. Returns count and bindings [{index, source_path, target_path, source_id, target_id}] in index order, paged with offset/limit, where source_id and target_id are the struct GUIDs of the two ends. Add bindings with add_state_tree_binding and remove them with remove_state_tree_binding.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param offset [integer] - Index of the first entry returned, counted from 0 (default 0). Read the next page at the reply's next_offset.
//   @param limit [integer] - Most entries returned per call, 1..1000 (default 100).
//   @returns { tree_path, count (entries in this page), bindings: [{ index, source_path, target_path, source_id, target_id }], total: int, offset: int, limit: int, returned: int, truncated: bool, next_offset: int|null }
TSharedPtr<FJsonObject> HandleListTreeBindings(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	FStateTreeEditorPropertyBindings* Bindings = ED->GetPropertyEditorBindings();

	TArray<TSharedPtr<FJsonValue>> BindingsJson;
	if (Bindings)
	{
		// GetBindings() returns TArrayView, not TArray — iterate directly.
		const TArrayView<const FStateTreePropertyPathBinding> All = Bindings->GetBindings();
		BindingsJson.Reserve(All.Num());
		for (int32 i = 0; i < All.Num(); ++i)
		{
			const FStateTreePropertyPathBinding& B = All[i];
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetNumberField(TEXT("index"),       i);
			Entry->SetStringField(TEXT("source_path"), B.GetSourcePath().ToString());
			Entry->SetStringField(TEXT("target_path"), B.GetTargetPath().ToString());
			Entry->SetStringField(TEXT("source_id"),   B.GetSourcePath().GetStructID().ToString());
			Entry->SetStringField(TEXT("target_id"),   B.GetTargetPath().GetStructID().ToString());
			BindingsJson.Add(MakeShared<FJsonValueObject>(Entry));
		}
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	mcp_common::ApplyListPage(BindingsJson, mcp_common::ReadListPage(Params), Data);
	Data->SetNumberField(TEXT("count"),     BindingsJson.Num());
	Data->SetArrayField (TEXT("bindings"),  BindingsJson);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// remove_state — remove a named state (optionally with descendants)
// ---------------------------------------------------------------------------
// MCP:remove_state - Remove one state, found by name at any depth, from a StateTree asset with its tasks, conditions and transitions, in one undo step, then save the asset without compiling it. With with_descendants true (the default) its child states go too; with false they are kept and take its place in its parent's list (or at the top level), in their order, as moved_children and new_parent report. states_removed counts the states that went, read back from the tree; removed is true only when the state left its list and that count is what had to go, else success is false. Transitions in other states that pointed at a removed state are left dangling: fix them with set_state_transition or remove_state_transition, then check with compile_state_tree. Idempotent: a name that matches no state changes and saves nothing and returns removed false with a note. A tree that does not load or has no editor data is an error. A failed save (for example while PIE runs) makes success false, with saved false and save_error, the removal only in memory. Inverse: add_state (top-level states only); see the hierarchy with get_state_tree_info.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name - Name of the state to remove, as get_state_tree_info lists it; the first state with that name in a depth-first walk is removed.
//   @param with_descendants - true (default) removes the state's whole subtree; false removes only the state and moves its children up one level, to where it was.
//   @returns { tree_path, state_name, removed, with_descendants, states_removed, moved_children: [string], new_parent (empty at the top level), remaining_top_level, saved, save_error?, note }
TSharedPtr<FJsonObject> HandleRemoveState(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, StateName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("state_name"), StateName)) { return Missing; }

	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	// Idempotency: if the named state isn't present, return removed:false
	// instead of an error so re-runs are no-ops. ResolveTreeAndState would surface
	// "State not found" as a hard error, which is the wrong shape for a destructive
	// idempotent command.
	UStateTreeState* State = FindStateByName(ED, FName(*StateName));
	if (!State)
	{
		// The no-op success: the hierarchy was read and holds no state of that name.
		TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
		Data->SetStringField(TEXT("state_name"),           StateName);
		Data->SetBoolField  (TEXT("removed"),              false);
		Data->SetBoolField  (TEXT("with_descendants"),     true); // default
		Data->SetNumberField(TEXT("remaining_top_level"),  ED->SubTrees.Num());
		Data->SetBoolField  (TEXT("saved"),                false);
		Data->SetStringField(TEXT("note"),                 TEXT("State was not present -- nothing to remove (idempotent no-op)."));
		return mcp_common::MakeNoChangeReply(Data, TEXT("FindStateByName (depth-first walk of the hierarchy) found no state of that name"));
	}

	bool bWithDescendants = true;
	Params->TryGetBoolField(TEXT("with_descendants"), bWithDescendants);

	// The list that owns the state -- the tree's SubTrees for a top-level state, else its parent's Children -- found
	// by the same depth-first walk FindStateByName uses, together with that parent (null at the top level).
	TArray<TObjectPtr<UStateTreeState>>* OwnerList = nullptr;
	UStateTreeState* OwnerParent = nullptr;
	int32 OwnerIndex = INDEX_NONE;
	TFunction<void(TArray<TObjectPtr<UStateTreeState>>&, UStateTreeState*)> Walk =
		[&](TArray<TObjectPtr<UStateTreeState>>& List, UStateTreeState* ListParent)
	{
		for (int32 i = 0; i < List.Num() && !OwnerList; ++i)
		{
			UStateTreeState* S = List[i];
			if (!S) { continue; }
			if (S == State) { OwnerList = &List; OwnerParent = ListParent; OwnerIndex = i; return; }
			Walk(S->Children, S);
		}
	};
	Walk(ED->SubTrees, nullptr);
	if (!OwnerList)
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("remove_state: state '%s' was found by name but is in no parent's list of states, so it cannot be removed. Nothing was changed."),
			*StateName));
	}

	const int32 StatesBefore = StateTree_CountAllStates(ED);
	// The states that must go: the whole subtree, or the state alone when its children move up.
	const int32 StatesToRemove = bWithDescendants ? CountStatesRecursive(State) : 1;

	// Recorded (Modify) BEFORE the change, as the StateTree editor's Delete State does: the owner of the list (the
	// parent state, or the editor data at the top level), the state itself and, when they move, its children -- so
	// undo restores a nested state as well as a top-level one.
	if (OwnerParent)
	{
		OwnerParent->Modify();
	}
	else
	{
		ED->Modify();
	}
	State->Modify();

	// with_descendants false: the children take the removed state's place in its parent's list, in their order, and
	// that parent becomes theirs -- the editor's own move (Children / SubTrees plus Parent), objects unchanged.
	TArray<TObjectPtr<UStateTreeState>> MovedChildren;
	if (!bWithDescendants)
	{
		MovedChildren = State->Children;
		for (UStateTreeState* Child : MovedChildren)
		{
			if (Child)
			{
				Child->Modify();
				Child->Parent = OwnerParent;
			}
		}
		State->Children.Reset();
	}
	OwnerList->RemoveAt(OwnerIndex, 1, EAllowShrinking::No);
	if (MovedChildren.Num() > 0)
	{
		OwnerList->Insert(MovedChildren, OwnerIndex);
	}
	State->Parent = nullptr;

	const int32 StatesRemoved = StatesBefore - StateTree_CountAllStates(ED);
	TArray<TSharedPtr<FJsonValue>> MovedNames;
	for (const UStateTreeState* Child : MovedChildren)
	{
		if (Child)
		{
			MovedNames.Add(MakeShared<FJsonValueString>(Child->Name.ToString()));
		}
	}

	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	// The tree read back: the state left its owner's list, and exactly the states that had to go are gone.
	const bool bRemoved = StatesRemoved == StatesToRemove
		&& !OwnerList->ContainsByPredicate([State](const TObjectPtr<UStateTreeState>& Entry) { return Entry == State; });
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetBoolField  (TEXT("removed"),             bRemoved);
	Data->SetBoolField  (TEXT("with_descendants"),    bWithDescendants);
	Data->SetNumberField(TEXT("states_removed"),      StatesRemoved);
	Data->SetArrayField (TEXT("moved_children"),      MovedNames);
	Data->SetStringField(TEXT("new_parent"),          OwnerParent ? OwnerParent->Name.ToString() : FString());
	Data->SetNumberField(TEXT("remaining_top_level"), ED->SubTrees.Num());
	Data->SetStringField(TEXT("note"),                TEXT(""));
	const bool bOk = bRemoved && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("remove_state")));
}

// ---------------------------------------------------------------------------
// remove_state_transition — remove a transition by index from a state's Transitions
// ---------------------------------------------------------------------------
// MCP:remove_state_transition - Remove one transition, with its conditions, from a state of a StateTree asset by its 0-based index, in one undo step, then save the asset without compiling it; later transitions shift down one index. Find the index in get_state_tree_info (transitions[].index, filtered by from_state). Use it to delete a transition; to change one in place use set_state_transition, to drop only a condition of it use remove_state_transition_condition; inverse: add_state_transition. An out-of-range index removes and saves nothing and still succeeds, with removed false and a note. A missing tree, editor data or state, or a missing transition_index, is an error. removed is read back (one transition fewer); a failed save (for example while PIE runs) makes success false, with saved false and save_error, the removal only in memory.
//   @renamed-from remove_transition
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state that owns the transition (its from_state); the first state with that name in a depth-first walk is used.
//   @param transition_index - 0-based index of the transition in that state's list, e.g. 0, as get_state_tree_info reports it (transitions[].index); required.
//   @returns { tree_path, state_name, transition_index, removed, remaining, saved }
TSharedPtr<FJsonObject> HandleRemoveTransition(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("transition_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("transition_index is required (int)"));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("transition_index"), Index);
	return StateTree_RemoveAtIndex(Data, Tree, State, State->Transitions, Index,
		TEXT("Index out of range -- nothing removed (idempotent no-op)."), TEXT("remove_state_transition"));
}

// ---------------------------------------------------------------------------
// remove_task — remove a task (by index) from a state's Tasks
// ---------------------------------------------------------------------------
// MCP:remove_task - Remove one task node from a state of a StateTree asset by its 0-based index, in one undo step, then save the asset without compiling it; later tasks shift down one index, and bindings that targeted the task are not cleaned up (remove_state_tree_binding). Find the index with list_tasks. For a tree-scoped task use remove_state_tree_global_task; inverse: add_state_task. An out-of-range index removes and saves nothing and still succeeds, with removed false and a note. A missing tree, editor data or state, or a missing task_index, is an error. A failed save (for example while PIE runs) makes success false, with saved false and save_error, the removal only in memory.Check the tree afterwards with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state that owns the task; the first state with that name in a depth-first walk is used.
//   @param task_index - 0-based index of the task in that state, e.g. 0, as list_tasks reports it (tasks[].index); required.
//   @returns { tree_path, state_name, task_index, removed, remaining, saved }
TSharedPtr<FJsonObject> HandleRemoveTask(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("task_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("task_index is required (int)"));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("task_index"),  Index);
	return StateTree_RemoveAtIndex(Data, Tree, State, State->Tasks, Index,
		TEXT("Index out of range -- nothing removed (idempotent no-op)."), TEXT("remove_task"));
}

// ---------------------------------------------------------------------------
// remove_evaluator — remove a tree-scoped evaluator (by index)
// ---------------------------------------------------------------------------
// MCP:remove_evaluator - Remove one evaluator node from a StateTree asset (evaluators are tree-scoped, so no state is named) by its 0-based index, in one undo step, then save the asset without compiling it; later evaluators shift down one index, and bindings that read from it are not cleaned up (remove_state_tree_binding). Find the index with list_evaluators. Inverse: add_evaluator; a tree-scoped task instead: remove_state_tree_global_task. An out-of-range index removes and saves nothing and still succeeds, with removed false and a note. A missing tree or editor data, or a missing evaluator_index, is an error. A failed save (for example while PIE runs) makes success false, with saved false and save_error, the removal only in memory.Check the tree afterwards with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param evaluator_index - 0-based index of the evaluator in the tree, e.g. 0, as list_evaluators reports it; required.
//   @returns { tree_path, evaluator_index, removed, remaining, saved }
TSharedPtr<FJsonObject> HandleRemoveEvaluator(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("evaluator_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("evaluator_index is required (int)"));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("evaluator_index"), Index);
	return StateTree_RemoveAtIndex(Data, Tree, ED, ED->Evaluators, Index,
		TEXT("Index out of range -- nothing removed (idempotent no-op)."), TEXT("remove_evaluator"));
}

// ---------------------------------------------------------------------------
// remove_state_tree_global_task — remove a tree-scoped global task (by index)
//   Inverse of add_state_tree_global_task. ED->GlobalTasks is a
//   TArray<FStateTreeEditorNode> (StateTreeEditorData.h), structurally
//   identical to ED->Evaluators — so this is an exact mirror of
//   remove_evaluator: RemoveAt is the symmetric inverse of the twin's
//   GlobalTasks.AddDefaulted_GetRef().
// ---------------------------------------------------------------------------
// MCP:remove_state_tree_global_task - Remove one global task node (a task of the whole tree, not of a state) from a StateTree asset by its 0-based index, in one undo step, then save the asset without compiling it; later global tasks shift down one index. Find the index with list_state_tree_global_tasks. For a task of one state use remove_task; inverse: add_state_tree_global_task. An out-of-range index removes and saves nothing and still succeeds, with removed false and a note. A missing tree or editor data, or a missing global_task_index, is an error. A failed save (for example while PIE runs) makes success false, with saved false and save_error, the removal only in memory.Check the tree afterwards with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param global_task_index - 0-based index of the global task, e.g. 0, as list_state_tree_global_tasks reports it (global_tasks[].index); required.
//   @returns { tree_path, global_task_index, removed, remaining, saved }
TSharedPtr<FJsonObject> HandleRemoveStateTreeGlobalTask(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("global_task_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("global_task_index is required (int)"));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("global_task_index"), Index);
	return StateTree_RemoveAtIndex(Data, Tree, ED, ED->GlobalTasks, Index,
		TEXT("Index out of range -- nothing removed (idempotent no-op)."), TEXT("remove_state_tree_global_task"));
}

// ---------------------------------------------------------------------------
// remove_state_tree_parameter — remove a root parameter from the tree's parameter bag
//   Inverse of add_state_tree_parameter. The root parameters live in the
//   FInstancedPropertyBag RootParameterPropertyBag (StateTreeEditorData.h).
//   FInstancedPropertyBag::RemovePropertyByName (PropertyBag.h, UE_API)
//   rebuilds the desc list + MigrateToNewBagStruct itself (PropertyBag.cpp
//   -> 1947), so the caller only calls it and saves.
//   NOTE: RemovePropertiesByName always returns Success even for an absent name
//   (it no-ops), so we probe existence via GetPropertyBagStruct() first — the
//   same descriptor-resolution idiom as set_state_tree_parameter — to report an honest
//   `removed` flag and stay idempotent when the parameter is already absent.
//   Addressing is by name (mirrors add_state_tree_parameter's `parameter_name`).
// ---------------------------------------------------------------------------
// MCP:remove_state_tree_parameter - Remove one parameter, by name, from the root parameter bag of a StateTree asset (the parameters that bindings and per-component overrides read), in one undo step, then save the asset without compiling it. Idempotent: a name the tree does not have (compared case-insensitively) changes and saves nothing and answers removed false with a note. Bindings that read the parameter are left in place: find them with list_state_tree_bindings and drop them with remove_state_tree_binding. Inverse: add_state_tree_parameter; to change only its value use set_state_tree_parameter; the current parameters: get_state_tree_info. A tree that does not load or has no editor data is an error. A failed save (for example while PIE runs, or with the .uasset read-only) makes success false, with saved false, save_error and the removal only in memory.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param parameter_name - Name of the root parameter, as get_state_tree_info lists it in parameters[].name, e.g. "Speed"; compared case-insensitively.
//   @returns { tree_path, parameter_name, removed, parameter_count, saved, save_error?, note? }
TSharedPtr<FJsonObject> HandleRemoveTreeParameter(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, ParamName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_name"), ParamName)) { return Missing; }
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	// Probe existence via the underlying UPropertyBag layout (same resolution
	// path as set_state_tree_parameter) — RemovePropertyByName returns Success even
	// for an absent name, so we must check first for an honest `removed` flag.
	const FName WantName(*ParamName);
	if (!StateTree_FindRootParameter(ED, WantName))
	{
		TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
		Data->SetStringField(TEXT("parameter_name"),  ParamName);
		Data->SetBoolField  (TEXT("removed"),         false);
		Data->SetNumberField(TEXT("parameter_count"), StateTree_RootParameterCount(ED));
		Data->SetBoolField  (TEXT("saved"),           false);
		Data->SetStringField(TEXT("note"),            TEXT("Parameter not found -- nothing removed (idempotent no-op)."));
		return mcp_common::MakeNoChangeReply(Data, TEXT("UPropertyBag::GetPropertyDescs of the root parameters holds no such name"));
	}

	// GetRootParametersPropertyBag() returns const& but the underlying bag is
	// mutable; the editor reflection pipeline was designed to mutate through
	// const access for editor-data convenience (same idiom as set_state_tree_parameter).
	ED->Modify();
	FInstancedPropertyBag& MutableBag = const_cast<FInstancedPropertyBag&>(ED->GetRootParametersPropertyBag());
	const EPropertyBagAlterationResult RemoveResult = MutableBag.RemovePropertyByName(WantName);
	if (RemoveResult != EPropertyBagAlterationResult::Success)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Failed to remove parameter '%s' (EPropertyBagAlterationResult=%d)"),
				*ParamName, (int32)RemoveResult));
	}
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	// The bag read back: no parameter of that name is left.
	const bool bRemoved = StateTree_FindRootParameter(ED, WantName) == nullptr;
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("parameter_name"),  ParamName);
	Data->SetBoolField  (TEXT("removed"),         bRemoved);
	Data->SetNumberField(TEXT("parameter_count"), StateTree_RootParameterCount(ED));
	// A failed save answers success false with saved false and save_error: the removal is only in memory.
	const bool bOk = bRemoved && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("remove_state_tree_parameter")));
}
// =========================================================================
// StateTree task & condition introspection + property get/set
//
// Reflection-driven: list_*_types enumerates registered StateTree task/condition
// structs via TObjectIterator<UScriptStruct> so an agent can discover what's
// available without engine docs. get/set_*_property round-trip a single struct
// field via FJsonObjectConverter (the standard struct<->json path).
//
// These commands are headless-safe: editor-only asset reads + reflection + property
// edits + SaveAssetPackage. No PIE, no runtime evaluation.

// ---------------------------------------------------------------------------
// Helpers (anonymous namespace) — reflection utilities shared by the introspection and evaluator commands.
// ---------------------------------------------------------------------------
namespace
{
	/** Walk every loaded UScriptStruct and collect those that derive from `Base` (excluding the ones tagged
	 *  Abstract so the agent only sees instantiable structs), sorted by name, then by path. */
	TArray<const UScriptStruct*> ListDerivedStructs(const UScriptStruct* Base)
	{
		TArray<const UScriptStruct*> Out;
		if (!Base) { return Out; }
		for (TObjectIterator<UScriptStruct> It; It; ++It)
		{
			UScriptStruct* S = *It;
			if (!S) { continue; }
			// UScriptStruct doesn't expose ClassFlags like UClass does. Abstract-ness is
			// exposed via the "Abstract" UHT metadata tag.
			if (S->HasMetaData(TEXT("Abstract"))) { continue; }
			if (!S->IsChildOf(Base)) { continue; }
			Out.AddUnique(S);
		}
		Out.Sort([](const UScriptStruct& A, const UScriptStruct& B)
		{
			const int32 ByName = A.GetName().Compare(B.GetName());
			return ByName != 0 ? ByName < 0 : A.GetPathName() < B.GetPathName();
		});
		return Out;
	}

	/** Serialize a single FProperty value from `Memory` (struct instance memory)
	 *  into a FJsonValue via FJsonObjectConverter. Returns nullptr on mismatch. */
	TSharedPtr<FJsonValue> PropertyToJsonValue(FProperty* Prop, const void* Memory)
	{
		if (!Prop || !Memory) { return nullptr; }
		const UStruct* OwnerStruct = Prop->GetOwnerStruct();
		if (!OwnerStruct) { return nullptr; }
		TSharedRef<FJsonObject> Box = MakeShared<FJsonObject>();
		if (!FJsonObjectConverter::UStructToJsonObject(OwnerStruct, const_cast<void*>(Memory), Box, 0, 0))
		{
			return nullptr;
		}
		// UStructToJsonObject serializes the WHOLE struct — pull out the single property the caller asked for.
		return Box->TryGetField(Prop->GetName());
	}

	/** Serialize a FJsonValue to a JSON FString for cheap equality comparison. */
	FString JsonValueToSerializedString(const TSharedPtr<FJsonValue>& Value)
	{
		if (!Value.IsValid()) { return FString(); }
		FString Out;
		TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Out);
		FJsonSerializer::Serialize(Value.ToSharedRef(), FString(), Writer);
		return Out;
	}

	/** The root parameter ParamName as JSON (the bag dumped through its layout BagStruct), or null. */
	TSharedPtr<FJsonValue> StateTree_RootParameterValue(const UStateTreeEditorData* ED, const UPropertyBag* BagStruct,
		const FString& ParamName)
	{
		TSharedRef<FJsonObject> Dump = MakeShared<FJsonObject>();
		if (BagStruct && FJsonObjectConverter::UStructToJsonObject(BagStruct,
			ED->GetRootParametersPropertyBag().GetValue().GetMemory(), Dump, 0, 0))
		{
			return Dump->TryGetField(ParamName);
		}
		return nullptr;
	}

	/** Apply a JSON value to a single FProperty on a struct instance by dumping the
	 *  whole struct to a JsonObject, replacing the targeted field, and re-applying
	 *  via JsonObjectToUStruct. JsonObjectToUStruct only overwrites fields present
	 *  in the source object, so other fields are preserved. This is the most
	 *  portable path — JsonValueToFProperty is not always exported. */
	bool ApplyJsonValueToProperty(FProperty* Prop, void* Memory, const TSharedPtr<FJsonValue>& Value)
	{
		if (!Prop || !Memory || !Value.IsValid()) { return false; }
		const UStruct* OwnerStruct = Prop->GetOwnerStruct();
		if (!OwnerStruct) { return false; }
		TSharedRef<FJsonObject> Box = MakeShared<FJsonObject>();
		if (!FJsonObjectConverter::UStructToJsonObject(OwnerStruct, Memory, Box, 0, 0))
		{
			return false;
		}
		Box->SetField(Prop->GetName(), Value);
		return FJsonObjectConverter::JsonObjectToUStruct(Box, OwnerStruct, Memory, 0, 0);
	}

	/** Resolve the FStateTreeEditorNode at a state-level slot (Tasks | EnterConditions | Considerations)
	 *  by index. Returns nullptr on OOR. */
	FStateTreeEditorNode* GetStateNodeByIndex(UStateTreeState* State,
		const TCHAR* SlotName, int32 Index)
	{
		if (!State) { return nullptr; }
		TArray<FStateTreeEditorNode>* Arr = nullptr;
		if (FCString::Strcmp(SlotName, TEXT("Tasks")) == 0)               { Arr = &State->Tasks; }
		else if (FCString::Strcmp(SlotName, TEXT("EnterConditions")) == 0) { Arr = &State->EnterConditions; }
		else if (FCString::Strcmp(SlotName, TEXT("Considerations")) == 0)  { Arr = &State->Considerations; }
		if (!Arr || !Arr->IsValidIndex(Index)) { return nullptr; }
		return &(*Arr)[Index];
	}

	/** GetStateNodeByIndex; on failure returns nullptr and fills OutError with OutOfRangeError. */
	FStateTreeEditorNode* StateTree_FindStateNode(UStateTreeState* State, const TCHAR* SlotName, int32 Index,
		const FString& OutOfRangeError, TSharedPtr<FJsonObject>& OutError)
	{
		FStateTreeEditorNode* Node = GetStateNodeByIndex(State, SlotName, Index);
		if (!Node)
		{
			OutError = mcp_common::MakeErrorReply(OutOfRangeError);
		}
		return Node;
	}

	/** Read a FJsonValue field from a TSharedPtr<FJsonObject> Params (params is a JsonObject).
	 *  FJsonObject::TryGetField is 1-arg and returns `const TSharedPtr<FJsonValue>*`
	 *  (nullptr if missing). Wrap that into a clean TSharedPtr return for callers. */
	TSharedPtr<FJsonValue> GetOptionalJsonValue(
		const TSharedPtr<FJsonObject>& Params, const FString& FieldName)
	{
		if (!Params.IsValid()) { return TSharedPtr<FJsonValue>(); }
		return Params->TryGetField(FieldName);
	}

	/** Read the required property and value params into OutPropName and OutValue; the error reply when one is missing. */
	TSharedPtr<FJsonObject> StateTree_ReadPropertyValue(const TSharedPtr<FJsonObject>& Params, FString& OutPropName,
		TSharedPtr<FJsonValue>& OutValue)
	{
		if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("property"), OutPropName))
		{
			return Missing;
		}
		OutValue = GetOptionalJsonValue(Params, TEXT("value"));
		if (!OutValue.IsValid())
		{
			return mcp_common::MakeErrorReply(TEXT("value is required"));
		}
		return nullptr;
	}

	/** { count, types: [{ name, struct_path }] } of the concrete structs deriving from Base, sorted by name, cut to
	 *  the page Params asks for (offset/limit); struct_path is the struct's own path, in whichever module declares it. */
	TSharedPtr<FJsonObject> StateTree_DerivedTypesData(const TSharedPtr<FJsonObject>& Params, const UScriptStruct* Base)
	{
		const TArray<const UScriptStruct*> Structs = ListDerivedStructs(Base);
		TArray<TSharedPtr<FJsonValue>> TypesJson;
		TypesJson.Reserve(Structs.Num());
		for (const UScriptStruct* S : Structs)
		{
			TSharedPtr<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("name"),        S->GetName());
			Entry->SetStringField(TEXT("struct_path"), S->GetPathName());
			TypesJson.Add(MakeShared<FJsonValueObject>(Entry));
		}
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		mcp_common::ApplyListPage(TypesJson, mcp_common::ReadListPage(Params), Data);
		Data->SetNumberField(TEXT("count"), TypesJson.Num());
		Data->SetArrayField (TEXT("types"), TypesJson);
		return Data;
	}

	/** Add class, instance_id and properties (the whole instance) of Node to Data; a node without a struct returns the error reply. */
	TSharedPtr<FJsonObject> StateTree_AddNodeDump(const TSharedPtr<FJsonObject>& Data, const FStateTreeEditorNode& Node,
		const TCHAR* NoStructError)
	{
		const UScriptStruct* Struct = Node.Node.GetScriptStruct();
		if (!Struct)
		{
			return mcp_common::MakeErrorReply(NoStructError);
		}
		TSharedPtr<FJsonObject> Props = MakeShared<FJsonObject>();
		FJsonObjectConverter::UStructToJsonObject(Struct, Node.Node.GetMemory(), Props.ToSharedRef(), 0, 0);
		Data->SetStringField(TEXT("class"),       Struct->GetName());
		Data->SetStringField(TEXT("instance_id"), Node.ID.ToString());
		Data->SetObjectField(TEXT("properties"),  Props);
		return nullptr;
	}

	/** The property PropName of Node's struct; on failure returns nullptr and fills OutError. */
	FProperty* StateTree_FindNodeProperty(const FStateTreeEditorNode& Node, const FString& PropName,
		const TCHAR* NoStructError, TSharedPtr<FJsonObject>& OutError)
	{
		const UScriptStruct* Struct = Node.Node.GetScriptStruct();
		if (!Struct)
		{
			OutError = mcp_common::MakeErrorReply(NoStructError);
			return nullptr;
		}
		FProperty* Prop = Struct->FindPropertyByName(FName(*PropName));
		if (!Prop)
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Property '%s' not found on struct %s"), *PropName, *Struct->GetName()));
		}
		return Prop;
	}

	/** Add property, type, has_value and value (the property PropName of Node's instance) to Data; on failure returns the error reply. */
	TSharedPtr<FJsonObject> StateTree_ReadNodeProperty(const TSharedPtr<FJsonObject>& Data, const FStateTreeEditorNode& Node,
		const FString& PropName, const TCHAR* NoStructError)
	{
		TSharedPtr<FJsonObject> Error;
		FProperty* Prop = StateTree_FindNodeProperty(Node, PropName, NoStructError, Error);
		if (!Prop) { return Error; }
		const TSharedPtr<FJsonValue> Value = PropertyToJsonValue(Prop, Node.Node.GetMemory());
		Data->SetStringField(TEXT("property"),  PropName);
		Data->SetStringField(TEXT("type"),      Prop->GetCPPType());
		Data->SetBoolField  (TEXT("has_value"), Value.IsValid());
		if (Value.IsValid()) { Data->SetField(TEXT("value"), Value); }
		return nullptr;
	}

	/**
	 * Whether the property Prop of the struct at Memory holds Value: Value is converted with FJsonObjectConverter into a
	 * scratch copy of the held value, as ApplyJsonValueToProperty converts it, and compared element by element with
	 * FProperty::Identical.
	 */
	bool StateTree_PropertyHoldsJson(FProperty* Prop, const void* Memory, const TSharedPtr<FJsonValue>& Value)
	{
		void* Expected = Prop->AllocateAndInitializeValue();
		Prop->CopyCompleteValue(Expected, Prop->ContainerPtrToValuePtr<void>(Memory));
		bool bHolds = FJsonObjectConverter::JsonValueToUProperty(Value, Prop, Expected, 0, 0);
		for (int32 Element = 0; bHolds && Element < Prop->ArrayDim; ++Element)
		{
			bHolds = Prop->Identical(Prop->ContainerPtrToValuePtr<void>(Memory, Element),
				static_cast<const uint8*>(Expected) + Element * Prop->GetElementSize(), PPF_None);
		}
		Prop->DestroyAndFreeValue(Expected);
		return bHolds;
	}

	/**
	 * Owner->Modify(), write Value into the property PropName of Node's struct, read it back, and save the tree. Returns
	 * the reply: an error when the property is missing or the write fails; otherwise property, set (the value read
	 * back is Value), value_changed, saved and new_value in Data, with success needing both the read-back and the save.
	 */
	TSharedPtr<FJsonObject> StateTree_WriteNodeProperty(const TSharedPtr<FJsonObject>& Data, FStateTreeEditorNode& Node,
		const FString& PropName, const TSharedPtr<FJsonValue>& Value, const TCHAR* NoStructError, UObject* Owner, UStateTree* Tree,
		const TCHAR* Command)
	{
		TSharedPtr<FJsonObject> Error;
		FProperty* Prop = StateTree_FindNodeProperty(Node, PropName, NoStructError, Error);
		if (!Prop) { return Error; }

		// Snapshot the old value to report value_changed (idempotent semantics).
		const TSharedPtr<FJsonValue> OldValue = PropertyToJsonValue(Prop, Node.Node.GetMemory());
		// Modify() before the write, so a transaction around the call records the old value, not the new one.
		Owner->Modify();
		void* Mem = Node.Node.GetMutableMemory();
		if (!ApplyJsonValueToProperty(Prop, Mem, Value))
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Failed to apply JSON value to property '%s' (type %s)"),
					*PropName, *Prop->GetCPPType()));
		}
		// Read back: the node's property holds the value asked for.
		const bool bHeld = StateTree_PropertyHoldsJson(Prop, Mem, Value);
		const TSharedPtr<FJsonValue> NewValue = PropertyToJsonValue(Prop, Mem);
		const bool bValueChanged = !(OldValue.IsValid() && NewValue.IsValid()
			&& JsonValueToSerializedString(OldValue) == JsonValueToSerializedString(NewValue));

		FString SaveError;
		const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

		Data->SetStringField(TEXT("property"),      PropName);
		Data->SetBoolField  (TEXT("set"),           bHeld);
		Data->SetBoolField  (TEXT("value_changed"), bValueChanged);
		Data->SetBoolField  (TEXT("saved"),         bSaved);
		if (NewValue.IsValid()) { Data->SetField(TEXT("new_value"), NewValue); }
		if (!bHeld)
		{
			mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
			return mcp_common::MakeOutcomeReply(Data, false, FString::Printf(
				TEXT("%s: property '%s' (%s) reads back %s after writing %s."),
				Command, *PropName, *Prop->GetCPPType(), *JsonValueToSerializedString(NewValue),
				*JsonValueToSerializedString(Value)));
		}
		return mcp_common::MakeSavedReply(Data, bSaved, Command, SaveError);
	}

	/**
	 * The condition node set/get_condition_property address: Conditions[CondIndex] of transition TransitionIdx when
	 * TargetKind is "transition", else EnterConditions[CondIndex]; on failure returns nullptr and fills OutError.
	 */
	FStateTreeEditorNode* StateTree_FindConditionNode(UStateTreeState* State, const FString& TargetKind,
		int32 TransitionIdx, int32 CondIndex, TSharedPtr<FJsonObject>& OutError)
	{
		if (TargetKind == TEXT("transition"))
		{
			if (!State->Transitions.IsValidIndex(TransitionIdx))
			{
				OutError = mcp_common::MakeErrorReply(
					FString::Printf(TEXT("transition_index %d out of range"), TransitionIdx));
				return nullptr;
			}
			if (!State->Transitions[TransitionIdx].Conditions.IsValidIndex(CondIndex))
			{
				OutError = mcp_common::MakeErrorReply(
					FString::Printf(TEXT("condition_index %d out of range"), CondIndex));
				return nullptr;
			}
			return &State->Transitions[TransitionIdx].Conditions[CondIndex];
		}
		return StateTree_FindStateNode(State, TEXT("EnterConditions"), CondIndex,
			FString::Printf(TEXT("Condition index %d out of range"), CondIndex), OutError);
	}
}

// ---------------------------------------------------------------------------
// list_task_types — enumerate StateTreeTaskBase derivatives
// ---------------------------------------------------------------------------
// MCP:list_task_types - List the StateTree task struct types (FStateTreeTaskBase and its children; structs tagged Abstract are skipped) of the modules loaded now, sorted by name, without changing anything: the names add_state_task and add_state_tree_global_task take as task_struct. A task from a plugin whose module is not loaded is not listed. struct_path is the struct's own path in the module that declares it (e.g. /Script/StateTreeModule.StateTreeDelayTask, /Script/GameplayStateTreeModule.StateTreeRunEnvQueryTask), so either field can be passed. Other node types: list_condition_types, list_evaluator_types; the tasks already on a state: list_tasks; on the whole tree: list_state_tree_global_tasks.
//   @param offset [integer] - Index of the first entry returned, counted from 0 (default 0). Read the next page at the reply's next_offset.
//   @param limit [integer] - Most entries returned per call, 1..1000 (default 100).
//   @returns { count (entries in this page), types: [{ name, struct_path }], total: int, offset: int, limit: int, returned: int, truncated: bool, next_offset: int|null }
TSharedPtr<FJsonObject> HandleListTaskTypes(
	const TSharedPtr<FJsonObject>& Params)
{
	return mcp_common::MakeOkReply(StateTree_DerivedTypesData(Params, FStateTreeTaskBase::StaticStruct()));
}

// ---------------------------------------------------------------------------
// get_task_info — full struct dump of a state's task instance
// ---------------------------------------------------------------------------
// MCP:get_task_info - Read one task of a named state in a StateTree asset without changing it: the task node's struct name (class), its instance_id and every property of the node struct as JSON (properties). The task's instance data is not included. Errors when the tree, its editor data or the state is missing, or task_index is out of range; state_name picks the first state with that name. List a state's tasks with list_tasks; read or write one field with get_task_property or set_task_property; global tasks: list_state_tree_global_tasks.
//   @param tree_path - Asset path to the UStateTree.
//   @param state_name [string!] - Name of the state.
//   @param task_index - 0-based index into State->Tasks.
//   @returns { tree_path, state_name, task_index, class, instance_id, properties: {...} }
TSharedPtr<FJsonObject> HandleGetTaskInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("task_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("task_index is required (int)"));
	}
	FStateTreeEditorNode* Node = StateTree_FindStateNode(State, TEXT("Tasks"), Index,
		FString::Printf(TEXT("Task index %d out of range (state has %d tasks)"), Index, State->Tasks.Num()), Err);
	if (!Node) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("task_index"),   Index);
	if (TSharedPtr<FJsonObject> DumpError = StateTree_AddNodeDump(Data, *Node, TEXT("Task node has no script struct")))
	{
		return DumpError;
	}
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// set_task_property — edit one field of a task instance via reflection
// ---------------------------------------------------------------------------
// MCP:set_task_property - Write one property of a task's node struct on a StateTree state (state_name + task_index) and save the tree. set_properties cannot reach a StateTree node, so use this; instance data is not reachable. value_changed is false when the value was already held (the tree is still saved). A failed save makes success false, with saved=false and save_error. set is read back: a value the property does not hold makes success false. No undo step, not compiled (compile_state_tree). Read with get_task_property.
//   @param tree_path - Asset path to the UStateTree.
//   @param state_name [string!] - Name of the state.
//   @param task_index - 0-based index into State->Tasks.
//   @param property - FProperty name on the task struct.
//   @param value [any!] - JSON value to apply (any FJsonObjectConverter-supported type).
//   @returns { tree_path, state_name, task_index, property, set, value_changed, saved, new_value?, save_error? }
TSharedPtr<FJsonObject> HandleSetTaskProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("task_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("task_index is required (int)"));
	}
	FString PropName;
	TSharedPtr<FJsonValue> Value;
	if (TSharedPtr<FJsonObject> Missing = StateTree_ReadPropertyValue(Params, PropName, Value)) { return Missing; }

	FStateTreeEditorNode* Node = StateTree_FindStateNode(State, TEXT("Tasks"), Index,
		FString::Printf(TEXT("Task index %d out of range"), Index), Err);
	if (!Node) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("task_index"),   Index);
	return StateTree_WriteNodeProperty(Data, *Node, PropName, Value,
		TEXT("Task node has no script struct"), State, Tree, TEXT("set_task_property"));
}

// ---------------------------------------------------------------------------
// get_task_property — read one field of a task instance
// ---------------------------------------------------------------------------
// MCP:get_task_property - Read one property of a task node on a StateTree state (task_index, from list_tasks) by reflection, without changing the asset. Use it instead of get_properties, which cannot address a node inside a state's Tasks array. Returns the value as JSON with its C++ type and has_value; only node struct properties are reachable, not instance data. Whole node: get_task_info; write: set_task_property.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the task; the command fails without it.
//   @param task_index - 0-based index into the state Tasks, as listed by list_tasks.
//   @param property - Name of a property on the task node struct, e.g. "FontScale" on a debug text task; case-insensitive.
//   @returns { tree_path, state_name, task_index, property, type, value, has_value }
TSharedPtr<FJsonObject> HandleGetTaskProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("task_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("task_index is required (int)"));
	}
	FString PropName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("property"), PropName)) { return Missing; }
	FStateTreeEditorNode* Node = StateTree_FindStateNode(State, TEXT("Tasks"), Index,
		FString::Printf(TEXT("Task index %d out of range"), Index), Err);
	if (!Node) { return Err; }
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("task_index"), Index);
	if (TSharedPtr<FJsonObject> ReadError = StateTree_ReadNodeProperty(Data, *Node, PropName, TEXT("Task node has no script struct")))
	{
		return ReadError;
	}
	return mcp_common::MakeOkReply(Data);
}

// =========================================================================
// StateTree Consideration CRUD, on par with the Task commands.
//
// FStateTreeState::Considerations is TArray<FStateTreeEditorNode> — the SAME
// type as ::Tasks — so the consideration commands work exactly like their Task
// siblings (remove_task / list_tasks / get_task_info / get_task_property /
// set_task_property), differing only in the array they address
// (State->Considerations) and the param name (consideration_index). State
// addressing, persistence (State->Modify() + SaveAssetPackage), reflection
// path (GetStateNodeByIndex(..., TEXT("Considerations"), ...)) and idempotent
// semantics are identical; add_consideration is the add side. Node CRUD leaves
// recompile to the explicit compile_state_tree — matching the Task siblings
// (no CompileIfChanged here).
//
// All headless-safe: editor-only authoring of EditorData. No PIE, no runtime.

// ---------------------------------------------------------------------------
// remove_consideration — remove a consideration (by index) from a state's Considerations
// ---------------------------------------------------------------------------
// MCP:remove_consideration - Remove one utility consideration, by 0-based index, from the Considerations of one state of a StateTree asset, in one undo step, then save the asset without compiling it; later considerations shift down one index, so a repeat call with the same index removes the next one. Find the index with list_considerations, or check the node first with get_consideration_info. An out-of-range index removes and saves nothing and still succeeds, with removed false and a note. A missing tree, editor data or state, or a missing consideration_index, is an error. A failed save makes success false, with saved false, save_error and the change only in memory. Inverse: add_consideration; other nodes of a state: remove_task, remove_state_enter_condition.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state that owns the consideration, as get_state_tree_info lists it; the first state with that name in a depth-first walk is used.
//   @param consideration_index - 0-based index into the state's Considerations, as list_considerations returns it (considerations[].index).
//   @returns { tree_path, state_name, consideration_index, removed, remaining, saved, note?, save_error? }
TSharedPtr<FJsonObject> HandleRemoveConsideration(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("consideration_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("consideration_index is required (int)"));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("consideration_index"), Index);
	return StateTree_RemoveAtIndex(Data, Tree, State, State->Considerations, Index,
		TEXT("index out of range -- idempotent no-op"), TEXT("remove_consideration"));
}

// ---------------------------------------------------------------------------
// list_considerations — considerations of a single state
// ---------------------------------------------------------------------------
// MCP:list_considerations - List the utility considerations of one state of a StateTree asset without changing it: count and, per consideration in array order, its index, class (the consideration struct name) and instance_id (the node GUID). A state with none gives count 0 and an empty list; a missing tree, editor data or state is an error. index is what get_consideration_info, get_consideration_property, set_consideration_property and remove_consideration take; add one with add_consideration. Other node lists of a state: list_tasks, list_conditions (enter conditions); tree-scoped nodes: list_evaluators, list_state_tree_global_tasks; every count at once: get_state_tree_info.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state; the first state with that name in a depth-first walk of the hierarchy is used.
//   @returns { tree_path, state_name, count, considerations: [{ index, class, instance_id }] }
TSharedPtr<FJsonObject> HandleListConsiderations(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("count"),          State->Considerations.Num());
	Data->SetArrayField (TEXT("considerations"), StateTree_NodeListToJson(State->Considerations));
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// get_consideration_info — full struct dump of a state's consideration instance
// ---------------------------------------------------------------------------
// MCP:get_consideration_info - Read one utility consideration of a state of a StateTree asset without changing it: its struct name (class), its instance_id (node GUID), every property of the node struct as JSON (properties), and its instance data -- the per-node values such as the Constant of a Constant consideration or the Input of a Float Input one -- as instance_data with its struct or class name in instance_type (both empty when the consideration has none). Use it to see a whole node at once; for one field use get_consideration_property, to write one set_consideration_property, and to find the index list_considerations. A missing tree, editor data or state, a missing consideration_index, or one out of range is an error.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state that owns the consideration; the first state with that name in a depth-first walk is used.
//   @param consideration_index - 0-based index of the consideration in that state, e.g. 0, as list_considerations reports it (index); required.
//   @returns { tree_path, state_name, consideration_index, class, instance_id, properties: {...}, instance_type: string, instance_data: {...} }
TSharedPtr<FJsonObject> HandleGetConsiderationInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("consideration_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("consideration_index is required (int)"));
	}
	FStateTreeEditorNode* Node = StateTree_FindStateNode(State, TEXT("Considerations"), Index,
		FString::Printf(TEXT("Consideration index %d out of range (state has %d considerations)"), Index, State->Considerations.Num()), Err);
	if (!Node) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("consideration_index"), Index);
	if (TSharedPtr<FJsonObject> DumpError = StateTree_AddNodeDump(Data, *Node, TEXT("Consideration node has no script struct")))
	{
		return DumpError;
	}
	// The consideration's instance data -- its FInstanceDataType, e.g. the Constant of a Constant consideration or the
	// Input of a Float Input one -- held by the editor node as a struct (Instance) or, for a class type, as an object
	// (InstanceObject); both members exist on FStateTreeEditorNode in 5.7 and 5.8. Empty when it has none.
	TSharedPtr<FJsonObject> InstanceProps = MakeShared<FJsonObject>();
	FString InstanceType;
	if (UObject* InstanceObject = Node->InstanceObject.Get())
	{
		InstanceType = InstanceObject->GetClass()->GetName();
		FJsonObjectConverter::UStructToJsonObject(InstanceObject->GetClass(), InstanceObject, InstanceProps.ToSharedRef(), 0, 0);
	}
	else if (const UScriptStruct* InstanceStruct = Node->Instance.GetScriptStruct())
	{
		InstanceType = InstanceStruct->GetName();
		FJsonObjectConverter::UStructToJsonObject(InstanceStruct, Node->Instance.GetMemory(), InstanceProps.ToSharedRef(), 0, 0);
	}
	Data->SetStringField(TEXT("instance_type"), InstanceType);
	Data->SetObjectField(TEXT("instance_data"), InstanceProps);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// set_consideration_property — edit one field of a consideration instance via reflection
// ---------------------------------------------------------------------------
// MCP:set_consideration_property - Write one property of a utility consideration node of a StateTree state (state_name, consideration_index) and save the asset. set_properties cannot reach it: the node is a struct in the state's Considerations list. Node struct properties only, not instance data. No undo, no compile (compile_state_tree); the same value again gives value_changed false yet saves, and a failed save makes success false, with saved=false and save_error. set is read back: a value the property does not hold makes success false. Read: get_consideration_property.
//   @param tree_path - Asset path to the UStateTree.
//   @param state_name [string!] - Name of the state.
//   @param consideration_index - 0-based index into State->Considerations.
//   @param property - FProperty name on the consideration struct.
//   @param value [any!] - JSON value to apply (any FJsonObjectConverter-supported type).
//   @returns { tree_path, state_name, consideration_index, property, set, value_changed, saved, new_value?, save_error? }
TSharedPtr<FJsonObject> HandleSetConsiderationProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("consideration_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("consideration_index is required (int)"));
	}
	FString PropName;
	TSharedPtr<FJsonValue> Value;
	if (TSharedPtr<FJsonObject> Missing = StateTree_ReadPropertyValue(Params, PropName, Value)) { return Missing; }

	FStateTreeEditorNode* Node = StateTree_FindStateNode(State, TEXT("Considerations"), Index,
		FString::Printf(TEXT("Consideration index %d out of range"), Index), Err);
	if (!Node) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("consideration_index"), Index);
	return StateTree_WriteNodeProperty(Data, *Node, PropName, Value,
		TEXT("Consideration node has no script struct"), State, Tree, TEXT("set_consideration_property"));
}

// ---------------------------------------------------------------------------
// get_consideration_property — read one field of a consideration instance
// ---------------------------------------------------------------------------
// MCP:get_consideration_property - Read one property of a utility consideration node on a StateTree state (consideration_index, from list_considerations) by reflection, without changing the asset. Use it instead of get_properties, which cannot address a node inside a state's Considerations array. Returns the value as JSON with its C++ type and has_value; only node struct properties are reachable, not instance data. Whole node: get_consideration_info; write: set_consideration_property.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the consideration; the command fails without it.
//   @param consideration_index - 0-based index into the state Considerations, as listed by list_considerations.
//   @param property - Name of a property on the consideration node struct; case-insensitive.
//   @returns { tree_path, state_name, consideration_index, property, type, value, has_value }
TSharedPtr<FJsonObject> HandleGetConsiderationProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("consideration_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("consideration_index is required (int)"));
	}
	FString PropName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("property"), PropName)) { return Missing; }
	FStateTreeEditorNode* Node = StateTree_FindStateNode(State, TEXT("Considerations"), Index,
		FString::Printf(TEXT("Consideration index %d out of range"), Index), Err);
	if (!Node) { return Err; }
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("consideration_index"), Index);
	if (TSharedPtr<FJsonObject> ReadError = StateTree_ReadNodeProperty(Data, *Node, PropName, TEXT("Consideration node has no script struct")))
	{
		return ReadError;
	}
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// list_condition_types — enumerate StateTreeConditionBase derivatives
// ---------------------------------------------------------------------------
// MCP:list_condition_types - List the concrete condition struct types (children of FStateTreeConditionBase, abstract ones skipped) of the loaded modules, sorted by name, for add_state_enter_condition and add_state_transition_condition. Returns count and types [{name, struct_path}]; struct_path is the struct's own path in the module that declares it, so either field can be passed.
//   @param offset [integer] - Index of the first entry returned, counted from 0 (default 0). Read the next page at the reply's next_offset.
//   @param limit [integer] - Most entries returned per call, 1..1000 (default 100).
//   @returns { count (entries in this page), types: [{ name, struct_path }], total: int, offset: int, limit: int, returned: int, truncated: bool, next_offset: int|null }
TSharedPtr<FJsonObject> HandleListConditionTypes(
	const TSharedPtr<FJsonObject>& Params)
{
	return mcp_common::MakeOkReply(StateTree_DerivedTypesData(Params, FStateTreeConditionBase::StaticStruct()));
}

// ---------------------------------------------------------------------------
// get_condition_info — full dump of a condition (state-level or transition-level)
// ---------------------------------------------------------------------------
// MCP:get_condition_info - Dump one condition node of a StateTree state as JSON without changing the asset: an enter condition of the state or, with target_kind "transition", a condition of one of its transitions. Returns class, instance_id and properties, the node struct fields (instance data is not included).
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the condition; the command fails without it.
//   @param target_kind - Which list to read: "state" (default, the state EnterConditions) or "transition" (the Conditions of transition transition_index); any other value reads the enter conditions.
//   @param transition_index - 0-based index into the state transitions; required when target_kind is "transition" and ignored otherwise.
//   @param condition_index - 0-based index into the selected condition list, as counted by list_conditions or get_state_tree_info (transitions[].condition_count).
//   @returns { tree_path, state_name, target_kind, transition_index, condition_index, class, instance_id, properties: {...} }
TSharedPtr<FJsonObject> HandleGetConditionInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	FString TargetKind = TEXT("state");
	Params->TryGetStringField(TEXT("target_kind"), TargetKind);
	TargetKind = TargetKind.ToLower();

	int32 CondIndex = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("condition_index"), CondIndex))
	{
		return mcp_common::MakeErrorReply(TEXT("condition_index is required (int)"));
	}

	FStateTreeEditorNode* Node = nullptr;
	int32 TransitionIdx = INDEX_NONE;
	// Read for every kind and used only by "transition" (a guarded read inside that branch would make
	// the catalog publish transition_index as required for the enter conditions too).
	int32 RequestedTransitionIdx = INDEX_NONE;
	const bool bHasTransitionIndex = Params->TryGetNumberField(TEXT("transition_index"), RequestedTransitionIdx);
	if (TargetKind == TEXT("transition"))
	{
		if (!bHasTransitionIndex)
		{
			return mcp_common::MakeErrorReply(
				TEXT("transition_index is required when target_kind=transition"));
		}
		TransitionIdx = RequestedTransitionIdx;
		if (!State->Transitions.IsValidIndex(TransitionIdx))
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("transition_index %d out of range"), TransitionIdx));
		}
		if (!State->Transitions[TransitionIdx].Conditions.IsValidIndex(CondIndex))
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("condition_index %d out of range (transition has %d conditions)"),
					CondIndex, State->Transitions[TransitionIdx].Conditions.Num()));
		}
		Node = &State->Transitions[TransitionIdx].Conditions[CondIndex];
	}
	else
	{
		Node = StateTree_FindStateNode(State, TEXT("EnterConditions"), CondIndex,
			FString::Printf(TEXT("Condition index %d out of range"), CondIndex), Err);
		if (!Node) { return Err; }
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("target_kind"),       TargetKind);
	if (TransitionIdx != INDEX_NONE) { Data->SetNumberField(TEXT("transition_index"), TransitionIdx); }
	Data->SetNumberField(TEXT("condition_index"),    CondIndex);
	if (TSharedPtr<FJsonObject> DumpError = StateTree_AddNodeDump(Data, *Node, TEXT("Condition node has no script struct")))
	{
		return DumpError;
	}
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// set_condition_property / get_condition_property
//   Same shape as task property helpers but routed to either EnterConditions
//   or a transition's Conditions list by `target_kind`.
// ---------------------------------------------------------------------------
// MCP:set_condition_property - Write one property of a condition node on a StateTree state by reflection and save the asset: an enter condition, or with target_kind "transition" a condition of transition transition_index. set_properties cannot reach it: the node is a struct in the state's condition list, addressed here by state_name and condition_index. Only node struct properties, not instance data. No undo step, no compile (compile_state_tree). The same value again gives value_changed false and still saves; a failed save makes success false, with saved=false and save_error. set is read back: a value the property does not hold makes success false. Read: get_condition_property.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the condition; the command fails without it.
//   @param target_kind - Which list holds the condition: "state" (default, EnterConditions) or "transition" (Conditions of transition transition_index); any other value means "state".
//   @param transition_index - 0-based index into the state transitions; used only when target_kind is "transition", where omitting it fails.
//   @param condition_index - 0-based index into the selected condition list; omitting it fails as out of range.
//   @param property - Name of a property on the condition node struct, e.g. "bInvert" on a compare condition; case-insensitive.
//   @param value [any!] - New value as JSON: a number, bool or string, or an object for a struct property, applied through FJsonObjectConverter.
//   @returns { tree_path, state_name, target_kind, transition_index, condition_index, property, set, value_changed, saved, new_value?, save_error? }
TSharedPtr<FJsonObject> HandleSetConditionProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	FString TargetKind = TEXT("state");
	Params->TryGetStringField(TEXT("target_kind"), TargetKind);
	TargetKind = TargetKind.ToLower();

	int32 CondIndex = INDEX_NONE;
	Params->TryGetNumberField(TEXT("condition_index"), CondIndex);
	int32 TransitionIdx = INDEX_NONE;
	Params->TryGetNumberField(TEXT("transition_index"), TransitionIdx);

	FString PropName;
	TSharedPtr<FJsonValue> Value;
	if (TSharedPtr<FJsonObject> Missing = StateTree_ReadPropertyValue(Params, PropName, Value)) { return Missing; }

	FStateTreeEditorNode* Node = StateTree_FindConditionNode(State, TargetKind, TransitionIdx, CondIndex, Err);
	if (!Node) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("target_kind"),    TargetKind);
	if (TransitionIdx != INDEX_NONE) { Data->SetNumberField(TEXT("transition_index"), TransitionIdx); }
	Data->SetNumberField(TEXT("condition_index"), CondIndex);
	return StateTree_WriteNodeProperty(Data, *Node, PropName, Value,
		TEXT("Condition node has no script struct"), State, Tree, TEXT("set_condition_property"));
}

// MCP:get_condition_property - Read one property of a condition node on a StateTree state by reflection, without changing the asset: an enter condition (condition_index), or with target_kind "transition" a condition of transition transition_index. Use it instead of get_properties, which cannot address a node inside a state's condition arrays. Returns the value as JSON with its C++ type and has_value; only node struct properties are reachable, not instance data. Whole node: get_condition_info; write: set_condition_property.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the condition; the command fails without it.
//   @param property - Name of a property on the condition node struct, e.g. "bInvert" on a compare condition; case-insensitive.
//   @param target_kind - Which list holds the condition: "state" (default, EnterConditions) or "transition" (Conditions of transition transition_index); any other value means "state".
//   @param condition_index - 0-based index into the selected condition list; omitting it fails as out of range.
//   @param transition_index - 0-based index into the state transitions; used only when target_kind is "transition", where omitting it fails.
//   @returns { tree_path, state_name, target_kind, transition_index, condition_index, property, type, value, has_value }
TSharedPtr<FJsonObject> HandleGetConditionProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	FString TargetKind = TEXT("state");
	Params->TryGetStringField(TEXT("target_kind"), TargetKind);
	TargetKind = TargetKind.ToLower();

	int32 CondIndex = INDEX_NONE;
	Params->TryGetNumberField(TEXT("condition_index"), CondIndex);
	int32 TransitionIdx = INDEX_NONE;
	Params->TryGetNumberField(TEXT("transition_index"), TransitionIdx);
	FString PropName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("property"), PropName)) { return Missing; }

	FStateTreeEditorNode* Node = StateTree_FindConditionNode(State, TargetKind, TransitionIdx, CondIndex, Err);
	if (!Node) { return Err; }

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("target_kind"),    TargetKind);
	if (TransitionIdx != INDEX_NONE) { Data->SetNumberField(TEXT("transition_index"), TransitionIdx); }
	Data->SetNumberField(TEXT("condition_index"), CondIndex);
	if (TSharedPtr<FJsonObject> ReadError = StateTree_ReadNodeProperty(Data, *Node, PropName, TEXT("Condition node has no script struct")))
	{
		return ReadError;
	}
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// remove_state_enter_condition — remove an enter condition by index
// ---------------------------------------------------------------------------
// MCP:remove_state_enter_condition - Remove one enter condition, by index, from a state of a StateTree asset and save the asset. An out-of-range index removes nothing and still succeeds, with removed false and a note. Returns removed, remaining and saved; a failed save makes success false, with save_error. For transition conditions use remove_state_transition_condition.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the condition; the command fails without it.
//   @param condition_index - 0-based index into the state EnterConditions, as listed by list_conditions.
//   @returns { tree_path, state_name, condition_index, removed, remaining, saved, note }
TSharedPtr<FJsonObject> HandleRemoveStateEnterCondition(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("condition_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("condition_index is required (int)"));
	}
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("condition_index"), Index);
	return StateTree_RemoveAtIndex(Data, Tree, State, State->EnterConditions, Index,
		TEXT("Index out of range -- nothing removed (idempotent no-op)."), TEXT("remove_state_enter_condition"));
}

// ---------------------------------------------------------------------------
// remove_state_transition_condition — remove a transition's condition by index
// ---------------------------------------------------------------------------
// MCP:remove_state_transition_condition - Remove one condition, by index, from a transition of a StateTree state and save the asset. An out-of-range transition_index is an error; an out-of-range condition_index removes nothing and still succeeds, with removed false. Returns removed, remaining and saved; a failed save makes success false, with save_error.
//   @renamed-from remove_transition_condition
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param state_name [string!] - Name of the state that owns the transition; the command fails without it.
//   @param transition_index - 0-based index into the state transitions, as listed by get_state_tree_info (transitions[].index).
//   @param condition_index - 0-based index into the Conditions of that transition.
//   @returns { tree_path, state_name, transition_index, condition_index, removed, remaining, saved, note }
TSharedPtr<FJsonObject> HandleRemoveTransitionCondition(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	int32 TIdx = INDEX_NONE, CIdx = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("transition_index"), TIdx))
	{
		return mcp_common::MakeErrorReply(TEXT("transition_index is required (int)"));
	}
	if (!Params->TryGetNumberField(TEXT("condition_index"), CIdx))
	{
		return mcp_common::MakeErrorReply(TEXT("condition_index is required (int)"));
	}
	if (!State->Transitions.IsValidIndex(TIdx))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("transition_index %d out of range"), TIdx));
	}
	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("transition_index"), TIdx);
	Data->SetNumberField(TEXT("condition_index"),  CIdx);
	return StateTree_RemoveAtIndex(Data, Tree, State, State->Transitions[TIdx].Conditions, CIdx,
		TEXT("Condition index out of range -- nothing removed (idempotent no-op)."), TEXT("remove_state_transition_condition"));
}// =========================================================================
// Evaluators + bindings + parameters + validation
//
//   - reflection over StateTreeEvaluatorBase derivatives (same helper as the task/condition reflection)
//   - reflection-based get/set on evaluator instances
//   - remove_state_tree_binding is the inverse of add_state_tree_binding
//   - set_state_tree_parameter updates an existing parameter value (add_state_tree_parameter
//     only adds)
//   - set_state_tree_global_task_property wraps the global-task setter path
//   - validate_state_tree runs the editor compile pipeline WITHOUT saving so an
//     agent can dry-run before committing; reports structured errors/warnings
//     (compile_state_tree both compiles and saves — that
//     is the wrong shape for "is this tree valid?")

// ---------------------------------------------------------------------------
// list_evaluator_types — enumerate StateTreeEvaluatorBase derivatives
// ---------------------------------------------------------------------------
// MCP:list_evaluator_types - List the concrete evaluator struct types (children of FStateTreeEvaluatorBase, abstract ones skipped) of the loaded modules, sorted by name, for add_evaluator. Returns count and types [{name, struct_path}]; struct_path is the struct's own path in the module that declares it, so either field can be passed.
//   @param offset [integer] - Index of the first entry returned, counted from 0 (default 0). Read the next page at the reply's next_offset.
//   @param limit [integer] - Most entries returned per call, 1..1000 (default 100).
//   @returns { count (entries in this page), types: [{ name, struct_path }], total: int, offset: int, limit: int, returned: int, truncated: bool, next_offset: int|null }
TSharedPtr<FJsonObject> HandleListEvaluatorTypes(
	const TSharedPtr<FJsonObject>& Params)
{
	return mcp_common::MakeOkReply(StateTree_DerivedTypesData(Params, FStateTreeEvaluatorBase::StaticStruct()));
}

// ---------------------------------------------------------------------------
// get_evaluator_info / set_evaluator_property / get_evaluator_property
//   Tree-scoped evaluator instance dump + reflection-driven get/set. Identical
//   shape to the task helpers but routed at UStateTreeEditorData::Evaluators.
// ---------------------------------------------------------------------------
// MCP:get_evaluator_info - Dump one tree-scoped evaluator of a StateTree asset as JSON without changing it. Returns evaluator_index, class, instance_id and properties, the node struct fields (instance data is not included). Find the index with list_evaluators.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param evaluator_index - 0-based index into the tree Evaluators, as listed by list_evaluators; out of range is an error.
//   @returns { tree_path, evaluator_index, class, instance_id, properties: {...} }
TSharedPtr<FJsonObject> HandleGetEvaluatorInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("evaluator_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("evaluator_index is required (int)"));
	}
	if (!ED->Evaluators.IsValidIndex(Index))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("evaluator_index %d out of range"), Index));
	}
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("evaluator_index"),  Index);
	if (TSharedPtr<FJsonObject> DumpError = StateTree_AddNodeDump(Data, ED->Evaluators[Index], TEXT("Evaluator node has no script struct")))
	{
		return DumpError;
	}
	return mcp_common::MakeOkReply(Data);
}

// MCP:set_evaluator_property - Write one property of a tree-scoped evaluator node of a StateTree asset (evaluator_index) by reflection and save the asset. set_properties cannot reach it: the evaluator is a struct in the tree's Evaluators list, not an addressable object. Only node struct properties are reachable, not instance data. No undo step and no compile (compile_state_tree). value_changed false means the value was already there; the asset is saved anyway, and a failed save makes success false, with saved=false and save_error. set is read back: a value the property does not hold makes success false. Read: get_evaluator_property; indexes: list_evaluators.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param evaluator_index - 0-based index into the tree Evaluators, as listed by list_evaluators; out of range is an error.
//   @param property - Name of a property on the evaluator node struct; case-insensitive.
//   @param value [any!] - New value as JSON: a number, bool or string, or an object for a struct property, applied through FJsonObjectConverter.
//   @returns { tree_path, evaluator_index, property, set, value_changed, saved, new_value?, save_error? }
TSharedPtr<FJsonObject> HandleSetEvaluatorProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("evaluator_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("evaluator_index is required (int)"));
	}
	FString PropName;
	TSharedPtr<FJsonValue> Value;
	if (TSharedPtr<FJsonObject> Missing = StateTree_ReadPropertyValue(Params, PropName, Value)) { return Missing; }
	if (!ED->Evaluators.IsValidIndex(Index))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("evaluator_index %d out of range"), Index));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("evaluator_index"), Index);
	return StateTree_WriteNodeProperty(Data, ED->Evaluators[Index], PropName, Value,
		TEXT("Evaluator node has no script struct"), ED, Tree, TEXT("set_evaluator_property"));
}

// MCP:get_evaluator_property - Read one property of a tree-scoped evaluator node of a StateTree asset (evaluator_index, from list_evaluators) by reflection, without changing it. Use it instead of get_properties, which cannot address a node inside the tree's Evaluators array. Returns the value as JSON with its C++ type and has_value; only node struct properties are reachable, not instance data. Whole node: get_evaluator_info; write: set_evaluator_property.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param evaluator_index - 0-based index into the tree Evaluators, as listed by list_evaluators; omitting it fails as out of range.
//   @param property - Name of a property on the evaluator node struct, e.g. "Name"; case-insensitive.
//   @returns { tree_path, evaluator_index, property, type, value, has_value }
TSharedPtr<FJsonObject> HandleGetEvaluatorProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	int32 Index = INDEX_NONE;
	Params->TryGetNumberField(TEXT("evaluator_index"), Index);
	FString PropName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("property"), PropName)) { return Missing; }
	if (!ED->Evaluators.IsValidIndex(Index))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("evaluator_index %d out of range"), Index));
	}
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("evaluator_index"), Index);
	if (TSharedPtr<FJsonObject> ReadError = StateTree_ReadNodeProperty(Data, ED->Evaluators[Index], PropName, TEXT("Evaluator node has no script struct")))
	{
		return ReadError;
	}
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// remove_state_tree_binding — drop the bindings whose target is one node property
// ---------------------------------------------------------------------------
// MCP:remove_state_tree_binding - Remove the property binding whose target is target_property on one node of a StateTree asset (and any binding to a sub-property of it), the way the StateTree editor clears a binding, then save the asset. Nothing bound there is not an error: removed is false and the asset is not saved. Returns removed, removed_count and remaining (bindings left in the tree); list them with list_state_tree_bindings.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param target_kind - Node list of the binding target: "task", "condition" (a state enter condition; "enter_condition" also works), "consideration", "transition" (a transition condition), "global_task" or "evaluator".
//   @param state_name - Name of the state that owns the target node; needed for the task, condition, consideration and transition kinds.
//   @param transition_index - 0-based index into the state transitions; used only by the transition kind.
//   @param target_index - 0-based index of the target node in its list, default 0; for the transition kind, the index into the Conditions of that transition.
//   @param target_property - Property path of the binding target on that node, as list_state_tree_bindings shows it in target_path, e.g. "BindableText".
//   @returns { tree_path, target_kind, state_name?, target_index, target_property, target_struct_id, removed, removed_count, remaining, saved }
TSharedPtr<FJsonObject> HandleRemoveTreeBinding(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	FString TargetKind, TargetProperty;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_kind"), TargetKind)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_property"), TargetProperty)) { return Missing; }
	TargetKind = TargetKind.TrimStartAndEnd().ToLower();
	if (TargetKind == TEXT("enter_condition"))
	{
		TargetKind = TEXT("condition");  // add_state_tree_binding's name for the same list
	}

	// Mirror the AddStateTreeBinding resolution: find the target FStateTreeEditorNode, whose ID
	// anchors the binding target path.
	FStateTreeEditorNode* TargetNode = nullptr;
	FString StateName;
	int32 TargetIndex = 0;
	int32 TransitionIdx = INDEX_NONE;

	Params->TryGetNumberField(TEXT("target_index"), TargetIndex);
	Params->TryGetNumberField(TEXT("transition_index"), TransitionIdx);
	Params->TryGetStringField(TEXT("state_name"), StateName);

	auto FindStateNode = [&]() -> FStateTreeEditorNode*
	{
		if (StateName.IsEmpty()) { return nullptr; }
		UStateTreeState* S = FindStateByName(ED, FName(*StateName));
		if (!S) { return nullptr; }
		if (TargetKind == TEXT("task"))
		{
			return S->Tasks.IsValidIndex(TargetIndex) ? &S->Tasks[TargetIndex] : nullptr;
		}
		if (TargetKind == TEXT("condition"))
		{
			return S->EnterConditions.IsValidIndex(TargetIndex) ? &S->EnterConditions[TargetIndex] : nullptr;
		}
		if (TargetKind == TEXT("consideration"))
		{
			return S->Considerations.IsValidIndex(TargetIndex) ? &S->Considerations[TargetIndex] : nullptr;
		}
		if (TargetKind == TEXT("transition"))
		{
			if (!S->Transitions.IsValidIndex(TransitionIdx)) { return nullptr; }
			return S->Transitions[TransitionIdx].Conditions.IsValidIndex(TargetIndex)
				? &S->Transitions[TransitionIdx].Conditions[TargetIndex] : nullptr;
		}
		return nullptr;
	};

	if (TargetKind == TEXT("global_task"))
	{
		if (!ED->GlobalTasks.IsValidIndex(TargetIndex))
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("target_index %d out of range for global_task"), TargetIndex));
		}
		TargetNode = &ED->GlobalTasks[TargetIndex];
	}
	else if (TargetKind == TEXT("evaluator"))
	{
		if (!ED->Evaluators.IsValidIndex(TargetIndex))
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("target_index %d out of range for evaluator"), TargetIndex));
		}
		TargetNode = &ED->Evaluators[TargetIndex];
	}
	else if (TargetKind == TEXT("task") || TargetKind == TEXT("condition") || TargetKind == TEXT("consideration")
		|| TargetKind == TEXT("transition"))
	{
		TargetNode = FindStateNode();
		if (!TargetNode)
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Could not resolve target node (kind=%s, state=%s, index=%d)"),
					*TargetKind, *StateName, TargetIndex));
		}
	}
	else
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Unsupported target_kind '%s' (use task|condition|consideration|transition|global_task|evaluator)"), *TargetKind));
	}
	const FGuid TargetID = TargetNode->ID;

	FStateTreeEditorPropertyBindings* Bindings = ED->GetPropertyEditorBindings();
	if (!Bindings)
	{
		return mcp_common::MakeErrorReply(TEXT("Tree has no property bindings"));
	}

	// The target path is built as add_state_tree_binding builds it. RemoveBindings comes from
	// FPropertyBindingBindingCollection; Includes also drops the bindings to sub-properties of the
	// target, as UStateTreeEditorData::RemovePropertyBinding (the editor's own removal) does.
	FPropertyBindingPath TargetPath;
	if (!TargetPath.FromString(TargetProperty))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("target_property '%s' is not a valid property path"), *TargetProperty));
	}
	TargetPath.SetStructID(TargetID);

	const int32 Before = Bindings->GetBindings().Num();
	ED->Modify();
	Bindings->RemoveBindings(TargetPath, FPropertyBindingBindingCollection::ESearchMode::Includes);
	const int32 Remaining = Bindings->GetBindings().Num();
	const int32 RemovedCount = Before - Remaining;

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("target_kind"), TargetKind);
	if (!StateName.IsEmpty()) { Data->SetStringField(TEXT("state_name"), StateName); }
	Data->SetNumberField(TEXT("target_index"), TargetIndex);
	Data->SetStringField(TEXT("target_property"), TargetProperty);
	Data->SetStringField(TEXT("target_struct_id"), TargetID.ToString());
	Data->SetBoolField(TEXT("removed"), RemovedCount > 0);
	Data->SetNumberField(TEXT("removed_count"), RemovedCount);
	Data->SetNumberField(TEXT("remaining"), Remaining);
	if (RemovedCount == 0)
	{
		// Nothing was bound to that target: no change, nothing to save.
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data, TEXT("FPropertyBindingBindingCollection::GetBindings count is unchanged after RemoveBindings"),
			TEXT("No binding targeted that property; nothing was removed or saved."));
	}
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("remove_state_tree_binding"));
}

// ---------------------------------------------------------------------------
// set_state_tree_parameter — update the value of an existing root parameter
// ---------------------------------------------------------------------------
// MCP:set_state_tree_parameter - Set the value of an existing root parameter of a StateTree asset and save it. Works for bool, byte, int32, int64, float, double, name, string and text parameters; array and other types return an error. Add the parameter first with add_state_tree_parameter. Returns value_changed, new_value and saved. set is read back through the bag's typed getter; a value the parameter does not hold, or a failed save (saved=false, save_error), makes success false.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param parameter - Name of a root parameter that already exists, as listed by get_state_tree_info (parameters[].name); an unknown name is an error.
//   @param value [any!] - New value as JSON matching the parameter type: true or false, a number, or a string for name, string and text parameters.
//   @returns { tree_path, parameter, set, value_changed, saved, new_value?, save_error? }
TSharedPtr<FJsonObject> HandleSetTreeParameter(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, ParamName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter"), ParamName)) { return Missing; }
	const TSharedPtr<FJsonValue> ValuePtr = GetOptionalJsonValue(Params, TEXT("value"));
	if (!ValuePtr.IsValid())
	{
		return mcp_common::MakeErrorReply(TEXT("value is required"));
	}
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	// Resolve descriptor via the underlying UPropertyBag (the typed layout),
	// not the FInstancedPropertyBag instance (which doesn't expose GetPropertyDescs).
	const UPropertyBag* BagStruct = ED->GetRootParametersPropertyBag().GetPropertyBagStruct();
	const FPropertyBagPropertyDesc* Desc = StateTree_FindRootParameter(ED, FName(*ParamName));
	if (!Desc)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Root parameter '%s' not found -- add it with add_state_tree_parameter first"),
				*ParamName));
	}

	// Snapshot the old value via FJsonObjectConverter round-trip over the bag struct.
	const TSharedPtr<FJsonValue> OldValue = StateTree_RootParameterValue(ED, BagStruct, ParamName);

	// Apply the JSON value via the typed setter matching EPropertyBagPropertyType.
	// GetRootParametersPropertyBag() returns const& but the underlying bag is mutable;
	// the editor reflection pipeline (CreateRootProperties + SetValueX) was designed
	// to mutate through const access for editor-data convenience.
	// Each case reads the bag back through the typed getter right after its write: bHeld is whether the parameter now
	// holds the value written (after the narrowing the case applies, which is what the bag stores).
	EPropertyBagResult SetResult = EPropertyBagResult::PropertyNotFound;
	bool bHeld = false;
	FInstancedPropertyBag& MutableBag = const_cast<FInstancedPropertyBag&>(ED->GetRootParametersPropertyBag());
	const FName BagName = Desc->Name;
	switch (Desc->ValueType)
	{
		case EPropertyBagPropertyType::Bool:
		{
			const bool Wanted = ValuePtr->AsBool();
			SetResult = MutableBag.SetValueBool(BagName, Wanted);
			const auto Read = MutableBag.GetValueBool(BagName);
			bHeld = Read.IsValid() && Read.GetValue() == Wanted;
			break;
		}
		case EPropertyBagPropertyType::Byte:
		{
			const uint8 Wanted = (uint8)FMath::Max(0, (int32)ValuePtr->AsNumber());
			SetResult = MutableBag.SetValueByte(BagName, Wanted);
			const auto Read = MutableBag.GetValueByte(BagName);
			bHeld = Read.IsValid() && Read.GetValue() == Wanted;
			break;
		}
		case EPropertyBagPropertyType::Int32:
		{
			const int32 Wanted = (int32)ValuePtr->AsNumber();
			SetResult = MutableBag.SetValueInt32(BagName, Wanted);
			const auto Read = MutableBag.GetValueInt32(BagName);
			bHeld = Read.IsValid() && Read.GetValue() == Wanted;
			break;
		}
		case EPropertyBagPropertyType::Int64:
		{
			const int64 Wanted = (int64)ValuePtr->AsNumber();
			SetResult = MutableBag.SetValueInt64(BagName, Wanted);
			const auto Read = MutableBag.GetValueInt64(BagName);
			bHeld = Read.IsValid() && Read.GetValue() == Wanted;
			break;
		}
		case EPropertyBagPropertyType::Float:
		{
			const float Wanted = (float)ValuePtr->AsNumber();
			SetResult = MutableBag.SetValueFloat(BagName, Wanted);
			const auto Read = MutableBag.GetValueFloat(BagName);
			bHeld = Read.IsValid() && FMath::IsNearlyEqual(Read.GetValue(), Wanted, FMath::Max(1e-6f, FMath::Abs(Wanted) * 1e-6f));
			break;
		}
		case EPropertyBagPropertyType::Double:
		{
			const double Wanted = ValuePtr->AsNumber();
			SetResult = MutableBag.SetValueDouble(BagName, Wanted);
			const auto Read = MutableBag.GetValueDouble(BagName);
			bHeld = Read.IsValid() && FMath::IsNearlyEqual(Read.GetValue(), Wanted, FMath::Max(1e-9, FMath::Abs(Wanted) * 1e-9));
			break;
		}
		case EPropertyBagPropertyType::Name:
		{
			FString Tmp; ValuePtr->TryGetString(Tmp);
			const FName Wanted(*Tmp);
			SetResult = MutableBag.SetValueName(BagName, Wanted);
			const auto Read = MutableBag.GetValueName(BagName);
			bHeld = Read.IsValid() && Read.GetValue() == Wanted;
			break;
		}
		case EPropertyBagPropertyType::String:
		{
			FString Tmp; ValuePtr->TryGetString(Tmp);
			SetResult = MutableBag.SetValueString(BagName, Tmp);
			const auto Read = MutableBag.GetValueString(BagName);
			bHeld = Read.IsValid() && Read.GetValue().Equals(Tmp, ESearchCase::CaseSensitive);
			break;
		}
		case EPropertyBagPropertyType::Text:
		{
			// SetValueString only writes an FStrProperty: a text parameter needs SetValueText.
			FString Tmp; ValuePtr->TryGetString(Tmp);
			SetResult = MutableBag.SetValueText(BagName, FText::FromString(Tmp));
			const auto Read = MutableBag.GetValueText(BagName);
			bHeld = Read.IsValid() && Read.GetValue().ToString().Equals(Tmp, ESearchCase::CaseSensitive);
			break;
		}
		default:
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Parameter type %s does not support value update via this command"),
					*UEnum::GetValueAsString(Desc->ValueType)));
	}
	if (SetResult != EPropertyBagResult::Success)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Failed to set parameter '%s' (EPropertyBagResult=%d, type=%s)"),
				*ParamName, (int32)SetResult, *UEnum::GetValueAsString(Desc->ValueType)));
	}

	// Read back new value via the same dump path.
	const TSharedPtr<FJsonValue> NewValue = StateTree_RootParameterValue(ED, BagStruct, ParamName);
	const bool bValueChanged = !(OldValue.IsValid() && NewValue.IsValid()
		&& JsonValueToSerializedString(OldValue) == JsonValueToSerializedString(NewValue));

	ED->Modify();
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetStringField(TEXT("parameter"),     ParamName);
	Data->SetBoolField  (TEXT("set"),           bHeld);
	Data->SetBoolField  (TEXT("value_changed"), bValueChanged);
	Data->SetBoolField  (TEXT("saved"),         bSaved);
	if (NewValue.IsValid()) { Data->SetField(TEXT("new_value"), NewValue); }
	if (!bHeld)
	{
		mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
		return mcp_common::MakeOutcomeReply(Data, false, FString::Printf(
			TEXT("set_state_tree_parameter: root parameter '%s' reads back %s after writing %s."),
			*ParamName, *JsonValueToSerializedString(NewValue), *JsonValueToSerializedString(ValuePtr)));
	}
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("set_state_tree_parameter"), SaveError);
}

// ---------------------------------------------------------------------------
// set_state_tree_global_task_property — set a property on a tree-scoped global task
// ---------------------------------------------------------------------------
// MCP:set_state_tree_global_task_property - Write one property of an existing global task's node struct in a StateTree asset, by global_task_index, and save the asset; despite the name it adds nothing (create the task with add_state_tree_global_task). set_properties cannot reach a StateTree node, so use this; instance data is not reachable. The tree is not compiled (compile_state_tree). Returns value_changed, new_value and saved; a failed save makes success false, with saved=false and save_error. set is read back: a value the property does not hold makes success false.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @param global_task_index - 0-based index into the tree GlobalTasks, as listed by list_state_tree_global_tasks; out of range is an error.
//   @param property - Name of a property on the global task node struct, e.g. "FontScale" on a debug text task; case-insensitive.
//   @param value [any!] - New value as JSON: a number, bool or string, or an object for a struct property, applied through FJsonObjectConverter.
//   @returns { tree_path, global_task_index, property, set, value_changed, saved, new_value?, save_error? }
TSharedPtr<FJsonObject> HandleAddStateTreeGlobalTaskProperty(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("tree_path"), TreePath)) { return Missing; }
	int32 Index = INDEX_NONE;
	if (!Params->TryGetNumberField(TEXT("global_task_index"), Index))
	{
		return mcp_common::MakeErrorReply(TEXT("global_task_index is required (int)"));
	}
	FString PropName;
	TSharedPtr<FJsonValue> Value;
	if (TSharedPtr<FJsonObject> Missing = StateTree_ReadPropertyValue(Params, PropName, Value)) { return Missing; }
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("Tree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }
	if (!ED->GlobalTasks.IsValidIndex(Index))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("global_task_index %d out of range"), Index));
	}

	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetNumberField(TEXT("global_task_index"), Index);
	return StateTree_WriteNodeProperty(Data, ED->GlobalTasks[Index], PropName, Value,
		TEXT("Global task node has no script struct"), ED, Tree, TEXT("set_state_tree_global_task_property"));
}

// ---------------------------------------------------------------------------
// validate_state_tree — dry-run compile (no save) with structured error report
// ---------------------------------------------------------------------------
// MCP:validate_state_tree - Compile a StateTree asset in memory and report its errors and warnings without saving: valid, compiled, error_count, warning_count and the messages. It still marks the package dirty and refreshes the compiled data in memory; compile_state_tree compiles and saves.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard".
//   @returns { tree_path, valid, compiled, error_count, warning_count, message_count, saved, errors: [{severity, message}], warnings: [{severity, message}], note }
TSharedPtr<FJsonObject> HandleValidateStateTree(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	if (!StateTree_ResolveEditorData(Params, TEXT("Tree has no EditorData"), Tree, Err))
	{
		return Err;
	}

	// Mark dirty — CompileStateTree expects a dirty tree to compile it.
	Tree->MarkPackageDirty();
	Tree->CompileIfChanged();

	// UStateTreeEditingSubsystem::CompileStateTree is a static helper
	// that takes (TNotNull<UStateTree*>, FStateTreeCompilerLog& InOutLog) and returns bool.
	// FStateTreeCompilerLog.Messages is protected, so we round-trip through the
	// public ToTokenizedMessages() helper to get severity-tagged tokens.
	FStateTreeCompilerLog Log;
	const bool bCompiled = UStateTreeEditingSubsystem::CompileStateTree(
		TNotNull<UStateTree*>(Tree), Log);

	const TArray<TSharedRef<FTokenizedMessage>> Tokens = Log.ToTokenizedMessages();
	TArray<TSharedPtr<FJsonValue>> ErrorsJson, WarningsJson;
	int32 ErrorCount = 0, WarnCount = 0;
	for (const TSharedRef<FTokenizedMessage>& Tok : Tokens)
	{
		const EMessageSeverity::Type Sev = Tok->GetSeverity();
		TSharedPtr<FJsonObject> E = MakeShared<FJsonObject>();
		E->SetStringField(TEXT("message"), Tok->ToText().ToString());
		if (Sev == EMessageSeverity::Error)
		{
			E->SetStringField(TEXT("severity"), TEXT("error"));
			ErrorsJson.Add(MakeShared<FJsonValueObject>(E));
			++ErrorCount;
		}
		else if (Sev == EMessageSeverity::Warning || Sev == EMessageSeverity::PerformanceWarning)
		{
			E->SetStringField(TEXT("severity"), TEXT("warning"));
			WarningsJson.Add(MakeShared<FJsonValueObject>(E));
			++WarnCount;
		}
	}

	const bool bValid = bCompiled && ErrorCount == 0;
	TSharedPtr<FJsonObject> Data = StateTree_NewTreeData(Tree);
	Data->SetBoolField  (TEXT("valid"),         bValid);
	Data->SetBoolField  (TEXT("compiled"),      bCompiled);
	Data->SetNumberField(TEXT("error_count"),   ErrorCount);
	Data->SetNumberField(TEXT("warning_count"), WarnCount);
	Data->SetNumberField(TEXT("message_count"), Tokens.Num());
	Data->SetBoolField  (TEXT("saved"),         false); // explicit: dry-run never saves
	Data->SetArrayField (TEXT("errors"),        ErrorsJson);
	Data->SetArrayField (TEXT("warnings"),      WarningsJson);
	Data->SetStringField(TEXT("note"),
		bValid
			? TEXT("Tree compiled cleanly. Use compile_state_tree to commit.")
			: TEXT("Tree has compile errors. Fix the listed issues and re-run validate_state_tree."));
	return mcp_common::MakeOkReply(Data);
}
// ===========================================================================
// Theme colors + component state tree path
// ===========================================================================

// MCP:get_state_tree_theme_colors - List the theme color palette of a StateTree asset (UStateTreeEditorData Colors) without changing it. Returns count and colors [{display_name, color_ref, r, g, b, a}], color_ref being the GUID that states point to. Takes state_tree_path, not tree_path; set colors with set_state_tree_theme_color.
//   @param state_tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard"; named state_tree_path here, unlike its sibling tools.
//   @returns { count, colors: [{display_name, color_ref, r, g, b, a}] }
TSharedPtr<FJsonObject> HandleGetStateThemeColors(const TSharedPtr<FJsonObject>& Params)
{
    FString TreePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("state_tree_path"), TreePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    UStateTree* Tree = Cast<UStateTree>(StaticLoadObject(UStateTree::StaticClass(), nullptr, *TreePath));
    if (!Tree)
    {
        return mcp_common::MakeErrorReply(FString::Printf(TEXT("StateTree not found: %s"), *TreePath));
    }
    UStateTreeEditorData* ED = Cast<UStateTreeEditorData>(Tree->EditorData);
    if (!ED)
    {
        return mcp_common::MakeErrorReply(TEXT("StateTree has no EditorData"));
    }

    TArray<TSharedPtr<FJsonValue>> ColorsJson;
    for (const FStateTreeEditorColor& C : ED->Colors)
    {
        TSharedPtr<FJsonObject> O = MakeShared<FJsonObject>();
        O->SetStringField(TEXT("display_name"), C.DisplayName);
        O->SetStringField(TEXT("color_ref"), C.ColorRef.ID.ToString(EGuidFormats::DigitsWithHyphens));
        O->SetNumberField(TEXT("r"), C.Color.R);
        O->SetNumberField(TEXT("g"), C.Color.G);
        O->SetNumberField(TEXT("b"), C.Color.B);
        O->SetNumberField(TEXT("a"), C.Color.A);
        ColorsJson.Add(MakeShared<FJsonValueObject>(O));
    }
    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    Data->SetNumberField(TEXT("count"), ColorsJson.Num());
    Data->SetArrayField(TEXT("colors"), ColorsJson);
    return mcp_common::MakeOkReply(Data);
}

// MCP:get_component_state_tree_path - Read which StateTree asset the UStateTreeComponent of an editor-world actor runs (its StateTreeRef), without changing anything. The actor is the first whose object name or editor label matches; an actor with no StateTreeComponent gives has_state_tree_component false and an empty state_tree_path, and a component with no tree bound an empty path. Bind or override with set_state_tree_component_parameter_override.
//   @param actor_label - Editor label or object name of the actor to inspect
//   @returns { actor_label, has_state_tree_component, component_name?, state_tree_path }
TSharedPtr<FJsonObject> HandleGetComponentStateTreePath(const TSharedPtr<FJsonObject>& Params)
{
    UWorld* World = nullptr;
    if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(World)) { return NoWorld; }
    FString ActorLabel;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    AActor* Actor = mcp_common::FindActorByName(World, ActorLabel);
    if (!Actor)
    {
        return mcp_common::MakeErrorReply(FString::Printf(TEXT("Actor not found: %s"), *ActorLabel));
    }

    const UStateTreeComponent* STComp = Actor->FindComponentByClass<UStateTreeComponent>();
    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    Data->SetStringField(TEXT("actor_label"), ActorLabel);
    Data->SetBoolField(TEXT("has_state_tree_component"), STComp != nullptr);
    FString Path;
    if (STComp)
    {
        Data->SetStringField(TEXT("component_name"), STComp->GetName());
        // The tree lives in the protected FStateTreeReference StateTreeRef (the component has no
        // UStateTree or soft-object member of its own), reached through reflection as
        // set_state_tree_component_parameter_override does.
        const FStructProperty* STRefProp = CastField<FStructProperty>(STComp->GetClass()->FindPropertyByName(TEXT("StateTreeRef")));
        if (!STRefProp || STRefProp->Struct != FStateTreeReference::StaticStruct())
        {
            return mcp_common::MakeErrorReply(
                TEXT("Could not locate the FStateTreeReference StateTreeRef member on UStateTreeComponent"));
        }
        const FStateTreeReference* Ref = STRefProp->ContainerPtrToValuePtr<FStateTreeReference>(STComp);
        const UStateTree* Bound = Ref ? Ref->GetStateTree() : nullptr;
        Path = Bound ? Bound->GetPathName() : FString();
    }
    Data->SetStringField(TEXT("state_tree_path"), Path);
    return mcp_common::MakeOkReply(Data);
}

// ===========================================================================
// add_consideration (utility AI on a state)
// ===========================================================================

// MCP:add_consideration - Append a utility consideration node (a struct deriving from FStateTreeConsiderationBase, with its default values) to the Considerations of one state of a StateTree asset, in one undo step, then save the asset without compiling it. Considerations score the state 0..1 when its parent picks children by utility (set_state_selection_behavior, e.g. TrySelectChildrenWithHighestUtility). Each call appends another node, even of a type the state already has, so a repeat call stacks a duplicate. A missing tree, editor data or state, or a struct that is not found or is not a consideration, is an error before anything changes; a failed save (for example while PIE runs) makes success false with the change only in memory. Set its values (Constant, Input...) with set_consideration_property; list them: list_considerations; inverse: remove_consideration; check the tree with compile_state_tree.
//   @param tree_path - Asset path of the StateTree, e.g. "/Game/AI/ST_Guard", as list_state_trees (trees[].path) returns it.
//   @param state_name [string!] - Name of the state that gets the consideration, as get_state_tree_info lists it; the first state with that name in a depth-first walk is used.
//   @param consideration_class - Consideration struct name or /Script path, a leading F optional (e.g. "StateTreeFloatInputConsideration"), or one of the aliases Constant, FloatInput / Float Input, EnumInput / Enum Input.
//   @returns { tree_path, state_name, consideration_class, consideration_count, added, saved }
TSharedPtr<FJsonObject> HandleAddConsideration(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ClassStr;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("consideration_class"), ClassStr)) { return Missing; }
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }

	// Friendlier aliases for the 3 built-in common considerations (state engine ships them as
	// FStateTreeConstant/FloatInput/EnumInputConsideration under UENUM(DisplayName="Constant"/etc.).
	// UHT strips the leading 'F' from struct reflection names, so ResolveScriptStructByName already
	// maps "FStateTreeConstantConsideration" and "StateTreeConstantConsideration" — aliases below cover
	// the user-facing DisplayNames "Constant" / "Float Input" / "Enum Input" which don't match any
	// reflection name directly.
	static const TMap<FString, FString> AliasMap = {
		{TEXT("Constant"),     TEXT("StateTreeConstantConsideration")},
		{TEXT("FloatInput"),   TEXT("StateTreeFloatInputConsideration")},
		{TEXT("Float Input"),  TEXT("StateTreeFloatInputConsideration")},
		{TEXT("EnumInput"),    TEXT("StateTreeEnumInputConsideration")},
		{TEXT("Enum Input"),   TEXT("StateTreeEnumInputConsideration")},
	};
	const FString* Resolved = AliasMap.Find(ClassStr);
	UScriptStruct* ConsType = StateTree_ResolveNodeStruct(Resolved ? *Resolved : ClassStr, FStateTreeConsiderationBase::StaticStruct(),
		FString::Printf(TEXT("Consideration struct not found: %s (alias or /Script path also tried)"), *ClassStr), Err);
	if (!ConsType) { return Err; }

	// The state owns Considerations (state-scoped, unlike Evaluators/GlobalTasks which are tree-scoped): recorded
	// before the append, so the call is one undo step.
	State->Modify();
	const bool bAdded = StateTree_AppendNode(State->Considerations, ED, ConsType);
	FString SaveError;
	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetStringField(TEXT("consideration_class"), ConsType->GetName());
	Data->SetNumberField(TEXT("consideration_count"), State->Considerations.Num());
	Data->SetBoolField(TEXT("added"), bAdded);
	const bool bOk = bAdded && bSaved;
	mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("add_consideration")));
}

// ===========================================================================
// set_state_tree_theme_color (preserves ColorRef UUID across updates)
// ===========================================================================

// MCP:set_state_tree_theme_color - Upsert a theme color in UStateTreeEditorData::Colors. CRITICAL: if a color with the same DisplayName (case-insensitive) already exists, its ColorRef UUID is preserved — state-level ColorRef references keep resolving, and the editor retains the original color identity in the asset's change history. Newly-created colors get a fresh UUID; the caller is responsible for re-binding any state ColorRefs that referenced an orphaned previous UUID. r/g/b default to 1.0; a defaults to 1.0. The engine stores Colors as a TSet<FStateTreeEditorColor> keyed on ColorRef (display name uniqueness is the caller's responsibility — duplicate names are allowed by the engine but produce ambiguous lookups downstream).
//   @param state_tree_path - Asset path of the UStateTree
//   @param color_name - Display name (required, case-insensitive lookup)
//   @param r - red 0..1 (default 1.0)
//   @param g - green 0..1 (default 1.0)
//   @param b - blue 0..1 (default 1.0)
//   @param a - alpha 0..1 (default 1.0)
//   @returns { state_tree_path, color_name, color_ref, r, g, b, a, was_new, saved }
TSharedPtr<FJsonObject> HandleSetStateThemeColor(
	const TSharedPtr<FJsonObject>& Params)
{
	FString TreePath, ColorName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("state_tree_path"), TreePath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("color_name"), ColorName)) { return Missing; }
	UStateTree* Tree = nullptr;
	TSharedPtr<FJsonObject> Err;
	UStateTreeEditorData* ED = StateTree_LoadEditorData(TreePath, TEXT("StateTree has no EditorData"), Tree, Err);
	if (!ED) { return Err; }

	FLinearColor NewColor = FLinearColor::White;
	double R = 1.0, G = 1.0, B = 1.0, A = 1.0;
	if (Params->TryGetNumberField(TEXT("r"), R)) { NewColor.R = static_cast<float>(R); }
	if (Params->TryGetNumberField(TEXT("g"), G)) { NewColor.G = static_cast<float>(G); }
	if (Params->TryGetNumberField(TEXT("b"), B)) { NewColor.B = static_cast<float>(B); }
	if (Params->TryGetNumberField(TEXT("a"), A)) { NewColor.A = static_cast<float>(A); }

	// Look for an existing entry with the same DisplayName (case-insensitive). When found,
	// PRESERVE its ColorRef UUID across the update — states that reference this color keep
	// resolving, and the asset's change history retains the original color identity.
	FStateTreeEditorColor Updated;
	bool bFoundExisting = false;
	for (const FStateTreeEditorColor& Existing : ED->Colors)
	{
		if (Existing.DisplayName.Equals(ColorName, ESearchCase::IgnoreCase))
		{
			Updated = Existing;          // copies ColorRef + DisplayName + Color
			bFoundExisting = true;
			break;
		}
	}

	if (bFoundExisting)
	{
		// TSet<FStateTreeEditorColor> is keyed on ColorRef (operator== / GetTypeHash both
		// compare ColorRef only). Remove-then-re-add with the same ColorRef yields a
		// single deduped entry preserving the original identity.
		ED->Colors.Remove(Updated);
	}
	else
	{
		// Fresh entry — default constructor auto-assigns a new GUID via FGuid::NewGuid().
		Updated.ColorRef = FStateTreeEditorColorRef(FGuid::NewGuid());
	}
	Updated.DisplayName = ColorName;
	Updated.Color = NewColor;
	ED->Colors.Add(Updated);

	const bool bSaved = mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("state_tree_path"), Tree->GetPathName());
	Data->SetStringField(TEXT("color_name"), ColorName);
	Data->SetStringField(TEXT("color_ref"), Updated.ColorRef.ID.ToString(EGuidFormats::DigitsWithHyphens));
	Data->SetNumberField(TEXT("r"), Updated.Color.R);
	Data->SetNumberField(TEXT("g"), Updated.Color.G);
	Data->SetNumberField(TEXT("b"), Updated.Color.B);
	Data->SetNumberField(TEXT("a"), Updated.Color.A);
	Data->SetBoolField(TEXT("was_new"), !bFoundExisting);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("set_state_tree_theme_color"));
}

// ===========================================================================
// set_state_tree_component_parameter_override (per-instance UStateTreeComponent)
// ===========================================================================

// MCP:set_state_tree_component_parameter_override - Override a single UStateTree root parameter on a UStateTreeComponent living on a placed actor. CRITICAL: the implementation calls UStateTreeStateTreeReference::SetPropertyOverridden(ParamGuid, true) — without this, the runtime reads from the asset default and the per-instance value is silently dropped. The value is written via FInstancedPropertyBag::SetValueSerializedString so the engine parses the string into the parameter's actual type (Bool/Int/Float/Vector/Struct/...). The tree must already declare the parameter; add it with add_state_tree_parameter first. Use clear_overrides=true to remove the override (asset default takes over again) without writing a value. Both paths are read back: value is the serialized value the component holds (requested_value the input), and success needs it to match with the override flag set, or, when clearing, no parameter left overridden (still_overridden lists them). If the component has no bound tree, pass state_tree_path to auto-bind before overriding (cold-start convenience); the public UStateTreeComponent::SetStateTree(UStateTree*) handles the bind through reflection on the protected StateTreeRef member.
//   @param actor_label - Actor label/name that owns the UStateTreeComponent (resolved against the editor world)
//   @param parameter_name - Root parameter name to override (must exist on the bound tree); required unless clear_overrides is true
//   @param value - String-encoded value; type-driven by the parameter's FPropertyBagPropertyDesc. Required unless clear_overrides is true
//   @param state_tree_path - Optional path to a UStateTree to bind the component to if no tree is already bound
//   @param clear_overrides - If true, drop all per-instance overrides on the component (asset defaults take over); value is ignored
//   @returns { actor_label, component_class, parameter_name, parameter_id, value (re-read), requested_value, was_overridden, cleared, saved, bound_tree, still_overridden? }
TSharedPtr<FJsonObject> HandleSetComponentParameterOverride(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	bool bClearOverrides = false;
	Params->TryGetBoolField(TEXT("clear_overrides"), bClearOverrides);

	UWorld* World = nullptr;
	if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(World)) { return NoWorld; }
	UStateTreeComponent* Comp = nullptr;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		AActor* Actor = *It;
		if (Actor && Actor->GetActorLabel() == ActorLabel)
		{
			Comp = Actor->FindComponentByClass<UStateTreeComponent>();
			if (Comp) { break; }
		}
	}
	if (!Comp)
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Actor '%s' not found or has no UStateTreeComponent"), *ActorLabel));
	}
	// UStateTreeComponent::StateTreeRef is protected; no public getter. Reach it
	// through FProperty reflection (FProperty::ContainerPtrToValuePtr is the canonical path
	// used by serialization / property accessors to bypass access control).
	FProperty* STRefProp = Comp->GetClass()->FindPropertyByName(TEXT("StateTreeRef"));
	FStructProperty* STRefStructProp = CastField<FStructProperty>(STRefProp);
	if (!STRefStructProp || STRefStructProp->Struct != FStateTreeReference::StaticStruct())
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Could not locate FStateTreeReference member on UStateTreeComponent (prop lookup failed)")));
	}
	FStateTreeReference* CompRefPtr = STRefStructProp->ContainerPtrToValuePtr<FStateTreeReference>(Comp);
	UStateTree* BoundTree = CompRefPtr ? CompRefPtr->GetMutableStateTree() : nullptr;
	FString StateTreePath;
	Params->TryGetStringField(TEXT("state_tree_path"), StateTreePath);

	// Cold-start path: if the component has no bound tree but the caller passed state_tree_path,
	// bind it via the PUBLIC UStateTreeComponent::SetStateTree(UStateTree*) API. This keeps the
	// reflection trickery scoped to read-side (we still need it for StateTreeRef access), and
	// avoids the user having to wire up another cmd just to bind.
	if (!BoundTree)
	{
		if (StateTreePath.IsEmpty())
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("StateTreeComponent on '%s' has no UStateTree asset bound; pass state_tree_path to auto-bind"), *ActorLabel));
		}
		UStateTree* TreeToBind = LoadObject<UStateTree>(nullptr, *StateTreePath);
		if (!TreeToBind)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("state_tree_path not found: %s"), *StateTreePath));
		}
		Comp->SetStateTree(TreeToBind);
		BoundTree = TreeToBind;
		// Refresh CompRefPtr: SetStateTree may have moved the underlying storage.
		CompRefPtr = STRefStructProp->ContainerPtrToValuePtr<FStateTreeReference>(Comp);
	}

	// Clear path: drop every per-instance override (asset defaults take over). Re-binding the same tree
	// re-syncs the parameter bag, and every flag still set after it is cleared one GUID at a time with
	// SetPropertyOverridden(false), so the outcome does not depend on what the re-sync keeps.
	if (bClearOverrides)
	{
		Comp->Modify();
		if (AActor* Owner = Comp->GetOwner()) { Owner->Modify(); }
		Comp->SetStateTree(BoundTree);
		if (const UPropertyBag* SyncedBag = CompRefPtr->GetParameters().GetPropertyBagStruct())
		{
			for (const FPropertyBagPropertyDesc& SyncedDesc : SyncedBag->GetPropertyDescs())
			{
				if (CompRefPtr->IsPropertyOverridden(SyncedDesc.ID))
				{
					CompRefPtr->SetPropertyOverridden(SyncedDesc.ID, false);
				}
			}
		}
		const bool bSaved = mcp_common::SaveAssetPackage(Comp->GetPackage(), Comp->GetOwner());
		// Read back: the component still references the tree, and none of its parameters is marked overridden.
		TArray<FString> StillOverridden;
		if (const UPropertyBag* RefBag = CompRefPtr->GetParameters().GetPropertyBagStruct())
		{
			for (const FPropertyBagPropertyDesc& ParamDesc : RefBag->GetPropertyDescs())
			{
				if (CompRefPtr->IsPropertyOverridden(ParamDesc.ID))
				{
					StillOverridden.Add(ParamDesc.Name.ToString());
				}
			}
		}
		const bool bCleared = CompRefPtr->GetStateTree() == BoundTree && StillOverridden.Num() == 0;
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		Data->SetStringField(TEXT("actor_label"), ActorLabel);
		Data->SetStringField(TEXT("component_class"), Comp->GetClass()->GetName());
		Data->SetBoolField(TEXT("cleared"), bCleared);
		Data->SetStringField(TEXT("bound_tree"), BoundTree ? BoundTree->GetPathName() : TEXT(""));
		Data->SetBoolField(TEXT("saved"), bSaved);
		if (StillOverridden.Num() > 0)
		{
			Data->SetArrayField(TEXT("still_overridden"), mcp_common::StringsToJson(StillOverridden));
		}
		return mcp_common::MakeOutcomeReply(Data, bCleared, bCleared ? FString() : FString::Printf(
			TEXT("set_state_tree_component_parameter_override: after re-binding '%s', the component on '%s' still marks %d parameter(s) overridden (%s) or references another tree."),
			*BoundTree->GetPathName(), *ActorLabel, StillOverridden.Num(), *FString::Join(StillOverridden, TEXT(", "))));
	}

	// Add/update path: locate the parameter, set its value, mark as overridden. Both reads go into
	// bools, not negated in the if: they are needed only here (the clear path returned above), and a
	// negated read would make the catalog require them for clear_overrides=true too.
	FString ParameterName, ValueStr;
	const bool bHasParameterName = Params->TryGetStringField(TEXT("parameter_name"), ParameterName);
	if (!bHasParameterName || ParameterName.IsEmpty())
	{
		return mcp_common::MakeErrorReply(TEXT("parameter_name is required when clear_overrides is false"));
	}
	const bool bHasValue = Params->TryGetStringField(TEXT("value"), ValueStr);
	if (!bHasValue)
	{
		return mcp_common::MakeErrorReply(TEXT("value is required when clear_overrides is false"));
	}

	// Same reflection path for the parameter bag accessor.
	FInstancedPropertyBag& Bag = CompRefPtr->GetMutableParameters();
	const FPropertyBagPropertyDesc* Desc = Bag.FindPropertyDescByName(FName(*ParameterName));
	if (!Desc)
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Root parameter '%s' not found on the bound tree"), *ParameterName));
	}

	const EPropertyBagResult SetResult = Bag.SetValueSerializedString(FName(*ParameterName), ValueStr);
	if (SetResult != EPropertyBagResult::Success)
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("SetValueSerializedString failed (%d) for parameter '%s' -- value '%s' is not parseable as the parameter type"),
			static_cast<int32>(SetResult), *ParameterName, *ValueStr));
	}

	// CRITICAL: without SetPropertyOverridden(true) the runtime reads the asset default
	// and the per-instance value is silently dropped. Source: StateTreeReference.h.
	CompRefPtr->SetPropertyOverridden(Desc->ID, true);

	Comp->Modify();
	if (AActor* Owner = Comp->GetOwner()) { Owner->Modify(); }
	const bool bSaved = mcp_common::SaveAssetPackage(Comp->GetPackage(), Comp->GetOwner());

	const bool bIsOverriddenNow = CompRefPtr->IsPropertyOverridden(Desc->ID);

	// Read the value back off the component's bag, against the request parsed the same way into a scratch copy of
	// that bag, so a value the engine normalises ("1" for a bool) still compares as the one stored.
	const FName ParamFName(*ParameterName);
	FInstancedPropertyBag ExpectedBag = CompRefPtr->GetParameters();
	const bool bExpectedParsed = ExpectedBag.SetValueSerializedString(ParamFName, ValueStr) == EPropertyBagResult::Success;
	const auto ExpectedText = ExpectedBag.GetValueSerializedString(ParamFName);
	const auto HeldText = CompRefPtr->GetParameters().GetValueSerializedString(ParamFName);
	const bool bValueHeld = bExpectedParsed && ExpectedText.IsValid() && HeldText.IsValid()
		&& HeldText.GetValue() == ExpectedText.GetValue();
	const bool bApplied = bIsOverriddenNow && bValueHeld;

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("actor_label"), ActorLabel);
	Data->SetStringField(TEXT("component_class"), Comp->GetClass()->GetName());
	Data->SetStringField(TEXT("parameter_name"), ParameterName);
	Data->SetStringField(TEXT("parameter_id"), Desc->ID.ToString(EGuidFormats::DigitsWithHyphens));
	Data->SetStringField(TEXT("value"), HeldText.IsValid() ? HeldText.GetValue() : FString());
	Data->SetStringField(TEXT("requested_value"), ValueStr);
	Data->SetBoolField(TEXT("was_overridden"), bIsOverriddenNow);
	Data->SetBoolField(TEXT("cleared"), false);
	Data->SetStringField(TEXT("bound_tree"), BoundTree ? BoundTree->GetPathName() : TEXT(""));
	Data->SetBoolField(TEXT("saved"), bSaved);
	return mcp_common::MakeOutcomeReply(Data, bApplied, bApplied ? FString() : FString::Printf(
		TEXT("set_state_tree_component_parameter_override: parameter '%s' on '%s' reads back overridden=%s, value '%s' after asking for '%s'."),
		*ParameterName, *ActorLabel, bIsOverriddenNow ? TEXT("true") : TEXT("false"),
		HeldText.IsValid() ? *HeldText.GetValue() : TEXT(""), *ValueStr));
}

// ===========================================================================
// set_state_transition (comprehensive transition metadata update)
// ===========================================================================

// MCP:set_state_transition - Update any subset of the fields of an existing transition of a state of a StateTree asset -- trigger, priority, type, target state, event tag and payload, enabled flag and delay -- in one undo step, then save the asset without compiling it. Only fields explicitly passed are written; everything else is preserved, and the reply reads every field back. Every input is checked before any is written: an unknown enum name, target_state, event_tag or payload_struct, or a missing or out-of-range transition_index, is an error naming each bad input, and nothing is changed or saved, so errors in a reply is always empty. A call that leaves every field as it was changes and saves nothing (changed false, saved false, a note). held reads every passed field back after the write; a field that does not hold, or a failed save (for example while PIE runs), makes success false. A new transition: add_state_transition; inverse: remove_state_transition; conditions: add_state_transition_condition.
//   @renamed-from update_transition
//   @param tree_path - Asset path of the UStateTree
//   @param state_name [string!] - State that owns the transition; the first state with that name in a depth-first walk of the hierarchy is used
//   @param transition_index - Index into the state's Transitions array (0-based, transitions[].index of get_state_tree_info); required
//   @param trigger - Optional EStateTreeTransitionTrigger name (None|OnStateCompleted|OnStateTick|OnEvent|OnDelta|...)
//   @param priority - Optional EStateTreeTransitionPriority name (Lowest|Low|Normal|High|Highest)
//   @param transition_type - Optional EStateTreeTransitionType name (None|Succeeded|Failed|GotoState|Parent|NextState|NextSelectableState|NextParent|NextSelectableParent)
//   @param target_state - Optional re-target by state name (only when you want to redirect the edge)
//   @param event_tag - Optional event tag as a literal FGameplayTag string (e.g. "GameplayCue.Movement.Jumped")
//   @param payload_struct - Optional UScriptStruct name or /Script path for the event payload
//   @param enabled - Optional bool (defaults preserved when omitted)
//   @param delay - Optional bool (when true, delay_duration and delay_variance are honored by the editor)
//   @param delay_duration - Optional number (seconds)
//   @param delay_variance - Optional number (seconds of random variance)
//   @returns { tree_path, state_name, transition_index, trigger, priority, transition_type, target_state, event_tag, payload_struct, enabled, delay, delay_duration, delay_variance, applied_fields: [string] (the fields passed), errors: [string], changed, held, saved, save_error?, note? }
TSharedPtr<FJsonObject> HandleUpdateTransition(
	const TSharedPtr<FJsonObject>& Params)
{
	UStateTree* Tree = nullptr; UStateTreeEditorData* ED = nullptr; TSharedPtr<FJsonObject> Err;
	UStateTreeState* State = ResolveTreeAndState(Params, TEXT("state_name"), Tree, ED, Err);
	if (!State) { return Err; }
	int32 Ti = -1;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredNumber(Params, TEXT("transition_index"), Ti)) { return Missing; }
	if (!State->Transitions.IsValidIndex(Ti))
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Invalid transition_index %d (state has %d transitions)"), Ti, State->Transitions.Num()));
	}
	FStateTreeTransition& T = State->Transitions[Ti];

	// Every input is parsed before any is written: an input that does not resolve makes the call an error that
	// names each such input, and the transition is left as it was.
	TArray<FString> Errors;

	// --- trigger (EStateTreeTransitionTrigger) ---
	FString TriggerStr;
	const bool bHasTrigger = Params->TryGetStringField(TEXT("trigger"), TriggerStr) && !TriggerStr.IsEmpty();
	EStateTreeTransitionTrigger Trig = EStateTreeTransitionTrigger::None;
	if (bHasTrigger && !ResolveEnumByName(TriggerStr, Trig))
	{
		Errors.Add(FString::Printf(TEXT("Unknown trigger: '%s'"), *TriggerStr));
	}

	// --- priority (EStateTreeTransitionPriority) ---
	FString PriorityStr;
	const bool bHasPriority = Params->TryGetStringField(TEXT("priority"), PriorityStr) && !PriorityStr.IsEmpty();
	EStateTreeTransitionPriority Prio = EStateTreeTransitionPriority::Normal;
	if (bHasPriority && !ResolveEnumByName(PriorityStr, Prio))
	{
		Errors.Add(FString::Printf(TEXT("Unknown priority: '%s'"), *PriorityStr));
	}

	// --- transition_type (EStateTreeTransitionType), applied to T.State.LinkType ---
	FString TypeStr;
	const bool bHasType = Params->TryGetStringField(TEXT("transition_type"), TypeStr) && !TypeStr.IsEmpty();
	EStateTreeTransitionType NewType = EStateTreeTransitionType::None;
	if (bHasType && !ResolveEnumByName(TypeStr, NewType))
	{
		Errors.Add(FString::Printf(TEXT("Unknown transition_type: '%s'"), *TypeStr));
	}

	// --- target_state (rebind by name -> resolve to state ID) ---
	FString TargetStateName;
	const bool bHasTarget = Params->TryGetStringField(TEXT("target_state"), TargetStateName) && !TargetStateName.IsEmpty();
	UStateTreeState* TargetState = bHasTarget ? FindStateByName(ED, FName(*TargetStateName)) : nullptr;
	if (bHasTarget && !TargetState)
	{
		Errors.Add(FString::Printf(TEXT("target_state not found: '%s'"), *TargetStateName));
	}

	// --- event_tag (FGameplayTag string), only meaningful when trigger=OnEvent ---
	FString EventTagStr;
	const bool bHasEventTag = Params->TryGetStringField(TEXT("event_tag"), EventTagStr) && !EventTagStr.IsEmpty();
	const FGameplayTag Tag = bHasEventTag
		? FGameplayTag::RequestGameplayTag(FName(*EventTagStr), /*ErrorIfNotFound=*/false) : FGameplayTag();
	if (bHasEventTag && !Tag.IsValid())
	{
		Errors.Add(FString::Printf(
			TEXT("event_tag is not a registered FGameplayTag: '%s' (add it to a GameplayTag table first)"), *EventTagStr));
	}

	// --- payload_struct (UScriptStruct name), only meaningful when trigger=OnEvent ---
	FString PayloadStructName;
	const bool bHasPayload = Params->TryGetStringField(TEXT("payload_struct"), PayloadStructName) && !PayloadStructName.IsEmpty();
	UScriptStruct* PayloadType = bHasPayload ? ResolveScriptStructByName(PayloadStructName) : nullptr;
	if (bHasPayload && !PayloadType)
	{
		Errors.Add(FString::Printf(
			TEXT("payload_struct not found: '%s' (use full struct name or /Script path)"), *PayloadStructName));
	}

	if (Errors.Num() > 0)
	{
		return mcp_common::MakeErrorReply(FString::Join(Errors, TEXT("; ")) + TEXT("; nothing was changed"));
	}

	// --- enabled (bTransitionEnabled), delay (bDelayTransition), delay_duration, delay_variance ---
	bool bEnabled = true;
	const bool bHasEnabled = Params->TryGetBoolField(TEXT("enabled"), bEnabled);
	bool bDelay = false;
	const bool bHasDelay = Params->TryGetBoolField(TEXT("delay"), bDelay);
	double DelayDur = 0.0;
	const bool bHasDelayDuration = Params->TryGetNumberField(TEXT("delay_duration"), DelayDur);
	double DelayVar = 0.0;
	const bool bHasDelayVariance = Params->TryGetNumberField(TEXT("delay_variance"), DelayVar);

	// Whether every passed field holds its requested value: read before the write (a call whose fields all hold
	// already changes and saves nothing) and again after it (the read-back).
	const auto PassedFieldsHold = [&]()
	{
		return (!bHasTrigger || T.Trigger == Trig)
			&& (!bHasPriority || T.Priority == Prio)
			&& (!bHasType || T.State.LinkType == NewType)
			&& (!TargetState || (T.State.Name == FName(*TargetStateName) && T.State.ID == TargetState->ID))
			&& (!bHasEventTag || T.RequiredEvent.Tag == Tag)
			&& (!PayloadType || T.RequiredEvent.PayloadStruct == PayloadType)
			&& (!bHasEnabled || T.bTransitionEnabled == bEnabled)
			&& (!bHasDelay || T.bDelayTransition == bDelay)
			&& (!bHasDelayDuration || FMath::IsNearlyEqual(T.DelayDuration, static_cast<float>(DelayDur)))
			&& (!bHasDelayVariance || FMath::IsNearlyEqual(T.DelayRandomVariance, static_cast<float>(DelayVar)));
	};
	const bool bChanged = !PassedFieldsHold();

	// The transition lives in the state, which is what the StateTree editor's details panel records when a
	// transition field is edited, so the change is one undo step.
	if (bChanged)
	{
		State->Modify();
	}

	TArray<TSharedPtr<FJsonValue>> AppliedFieldsJson;
	if (bHasTrigger)
	{
		T.Trigger = Trig;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("trigger")));
	}
	if (bHasPriority)
	{
		T.Priority = Prio;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("priority")));
	}
	if (bHasType)
	{
		T.State.LinkType = NewType;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("transition_type")));
	}
	if (TargetState)
	{
		T.State.Name = FName(*TargetStateName);
		T.State.ID = TargetState->ID;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("target_state")));
	}
	if (bHasEventTag)
	{
		T.RequiredEvent.Tag = Tag;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("event_tag")));
	}
	if (PayloadType)
	{
		T.RequiredEvent.PayloadStruct = PayloadType;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("payload_struct")));
	}
	if (bHasEnabled)
	{
		T.bTransitionEnabled = bEnabled;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("enabled")));
	}
	if (bHasDelay)
	{
		T.bDelayTransition = bDelay;
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("delay")));
	}
	if (bHasDelayDuration)
	{
		T.DelayDuration = static_cast<float>(DelayDur);
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("delay_duration")));
	}
	if (bHasDelayVariance)
	{
		T.DelayRandomVariance = static_cast<float>(DelayVar);
		AppliedFieldsJson.Add(MakeShared<FJsonValueString>(TEXT("delay_variance")));
	}

	FString SaveError;
	const bool bSaved = bChanged && mcp_common::SaveAssetPackage(Tree->GetPackage(), Tree, SaveError);
	const bool bHeld = PassedFieldsHold();

	TSharedPtr<FJsonObject> Data = StateTree_NewStateData(Tree, State);
	Data->SetNumberField(TEXT("transition_index"), Ti);
	Data->SetStringField(TEXT("trigger"), EnumToName(T.Trigger));
	Data->SetStringField(TEXT("priority"), EnumToName(T.Priority));
	Data->SetStringField(TEXT("transition_type"), EnumToName(T.State.LinkType));
	Data->SetStringField(TEXT("target_state"), T.State.Name.ToString());
	Data->SetStringField(TEXT("event_tag"), T.RequiredEvent.Tag.ToString());
	Data->SetStringField(TEXT("payload_struct"),
		T.RequiredEvent.PayloadStruct ? T.RequiredEvent.PayloadStruct->GetName() : TEXT(""));
	Data->SetBoolField(TEXT("enabled"), T.bTransitionEnabled);
	Data->SetBoolField(TEXT("delay"), T.bDelayTransition);
	Data->SetNumberField(TEXT("delay_duration"), T.DelayDuration);
	Data->SetNumberField(TEXT("delay_variance"), T.DelayRandomVariance);
	Data->SetArrayField(TEXT("applied_fields"), AppliedFieldsJson);
	// A bad input is an error before anything is written, so a reply that gets here has none.
	Data->SetArrayField(TEXT("errors"), TArray<TSharedPtr<FJsonValue>>());
	Data->SetBoolField(TEXT("changed"), bChanged);
	Data->SetBoolField(TEXT("held"), bHeld);
	if (bChanged)
	{
		mcp_common::AddSaveOutcome(Data, bSaved, SaveError);
	}
	else
	{
		Data->SetBoolField(TEXT("saved"), false);
		Data->SetStringField(TEXT("note"), TEXT("The transition already has those values; nothing changed and nothing was saved."));
	}
	const bool bOk = bHeld && (!bChanged || bSaved);
	return mcp_common::MakeOutcomeReply(Data, bOk, bOk ? FString() : mcp_common::SavedOutcomeError(TEXT("set_state_transition")));
}

const McpCommandFamilies::FRegistrar Registration =
{
	{ TEXT("add_consideration"), &HandleAddConsideration },
	{ TEXT("add_state"), &HandleAddState },
	{ TEXT("add_state_enter_condition"), &HandleAddStateEnterCondition },
	{ TEXT("add_evaluator"), &HandleAddStateEvaluator },
	{ TEXT("add_state_task"), &HandleAddStateTask },
	{ TEXT("add_state_transition"), &HandleAddStateTransition },
	{ TEXT("add_state_tree_binding"), &HandleAddStateTreeBinding },
	{ TEXT("add_state_tree_global_task"), &HandleAddStateTreeGlobalTask },
	{ TEXT("set_state_tree_global_task_property"), &HandleAddStateTreeGlobalTaskProperty },
	{ TEXT("add_state_transition_condition"), &HandleAddTransitionCondition },
	{ TEXT("add_state_tree_parameter"), &HandleAddTreeParameter },
	{ TEXT("compile_state_tree"), &HandleCompileStateTree },
	{ TEXT("create_state_tree"), &HandleCreateStateTree },
	{ TEXT("get_component_state_tree_path"), &HandleGetComponentStateTreePath },
	{ TEXT("get_condition_info"), &HandleGetConditionInfo },
	{ TEXT("get_condition_property"), &HandleGetConditionProperty },
	{ TEXT("get_consideration_info"), &HandleGetConsiderationInfo },
	{ TEXT("get_consideration_property"), &HandleGetConsiderationProperty },
	{ TEXT("get_evaluator_info"), &HandleGetEvaluatorInfo },
	{ TEXT("get_evaluator_property"), &HandleGetEvaluatorProperty },
	{ TEXT("get_state_tree_theme_colors"), &HandleGetStateThemeColors },
	{ TEXT("get_state_tree_info"), &HandleGetStateTreeInfo },
	{ TEXT("get_task_info"), &HandleGetTaskInfo },
	{ TEXT("get_task_property"), &HandleGetTaskProperty },
	{ TEXT("list_condition_types"), &HandleListConditionTypes },
	{ TEXT("list_conditions"), &HandleListConditions },
	{ TEXT("list_considerations"), &HandleListConsiderations },
	{ TEXT("list_evaluator_types"), &HandleListEvaluatorTypes },
	{ TEXT("list_evaluators"), &HandleListEvaluators },
	{ TEXT("list_state_tree_global_tasks"), &HandleListGlobalTasks },
	{ TEXT("list_state_trees"), &HandleListStateTrees },
	{ TEXT("list_task_types"), &HandleListTaskTypes },
	{ TEXT("list_tasks"), &HandleListTasks },
	{ TEXT("list_state_tree_bindings"), &HandleListTreeBindings },
	{ TEXT("remove_consideration"), &HandleRemoveConsideration },
	{ TEXT("remove_evaluator"), &HandleRemoveEvaluator },
	{ TEXT("remove_state"), &HandleRemoveState },
	{ TEXT("remove_state_enter_condition"), &HandleRemoveStateEnterCondition },
	{ TEXT("remove_state_tree_global_task"), &HandleRemoveStateTreeGlobalTask },
	{ TEXT("remove_task"), &HandleRemoveTask },
	{ TEXT("remove_state_transition"), &HandleRemoveTransition },
	{ TEXT("remove_state_transition_condition"), &HandleRemoveTransitionCondition },
	{ TEXT("remove_state_tree_binding"), &HandleRemoveTreeBinding },
	{ TEXT("remove_state_tree_parameter"), &HandleRemoveTreeParameter },
	{ TEXT("set_state_tree_component_parameter_override"), &HandleSetComponentParameterOverride },
	{ TEXT("set_condition_property"), &HandleSetConditionProperty },
	{ TEXT("set_consideration_property"), &HandleSetConsiderationProperty },
	{ TEXT("set_evaluator_property"), &HandleSetEvaluatorProperty },
	{ TEXT("set_state_completion_type"), &HandleSetStateCompletionType },
	{ TEXT("set_state_selection_behavior"), &HandleSetStateSelectionBehavior },
	{ TEXT("set_state_tree_theme_color"), &HandleSetStateThemeColor },
	{ TEXT("set_state_tree_root"), &HandleSetStateTreeRoot },
	{ TEXT("set_state_type"), &HandleSetStateType },
	{ TEXT("set_task_property"), &HandleSetTaskProperty },
	{ TEXT("set_state_tree_parameter"), &HandleSetTreeParameter },
	{ TEXT("set_state_transition"), &HandleUpdateTransition },
	{ TEXT("validate_state_tree"), &HandleValidateStateTree },
};
} // namespace UEAgentStateTreeCommands
