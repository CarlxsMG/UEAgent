// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"
#include "Misc/EngineVersionComparison.h" // UE_VERSION_OLDER_THAN: the UE 5.7 paths
#include "Commands/Data/DataAuthoringUtils.h"

#include "Internationalization/StringTable.h"        // UStringTable (Engine)
#include "Internationalization/StringTableCore.h"     // FStringTable / FStringTableRef (Core)
#include "Internationalization/TextKey.h"             // FTextKey (Core)
#include "Internationalization/Internationalization.h" // FInternationalization (Core) — get/set_active_culture
#include "Internationalization/Culture.h"              // FCulture (Core)

#include "LocalizationSettings.h"              // ULocalizationSettings (Localization)
#include "LocalizationTargetTypes.h"           // ULocalizationTarget/ULocalizationTargetSet (Localization)
#include "LocalizationConfigurationScript.h"   // LocalizationConfigurationScript:: namespace (Localization)
#include "Commandlets/GatherTextCommandlet.h"   // UGatherTextCommandlet (UnrealEd)

#include "UObject/UObjectGlobals.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "EditorAssetLibrary.h"
#include "Misc/PackageName.h"
#include "ScopedTransaction.h"

/**
 * String table and localization commands.
 *
 * Authors UStringTable assets: a localization table of Key -> SourceString pairs under a single namespace,
 * each entry a localizable string keyed by an FTextKey, with optional per-entry metadata. Also reads and
 * sets the editor's active culture, and lists, gathers and compiles Localization Dashboard targets.
 *
 * UStringTable (Engine) only wraps the data: GetMutableStringTable() / GetStringTable() return the
 * FStringTable (Core) that holds the namespace, the source strings and their metadata. FStringTableRef is
 * TSharedRef<FStringTable, ThreadSafe>, and an FString converts implicitly to FTextKey.
 *
 * UStringTable is UCLASS(MinimalAPI), but every method used here is explicitly ENGINE_API, so they link.
 */
namespace UEAgentStringTableCommands
{

// MCP-DOMAIN: DataAsset

namespace
{
    UStringTable* LoadStringTableAt(const FString& Path)
    {
        return Cast<UStringTable>(StaticLoadObject(UStringTable::StaticClass(), nullptr, *Path));
    }

    int32 CountSourceStrings(const UStringTable* Table)
    {
        if (!Table)
        {
            return 0;
        }
        int32 Count = 0;
        Table->GetStringTable()->EnumerateSourceStrings(
            [&Count](const FString& /*Key*/, const FString& /*Source*/) -> bool
            {
                ++Count;
                return true; // continue
            });
        return Count;
    }

    // Enumerate an entry's metadata (id -> value) into a JSON object. Shared by the
    // metadata commands and the entries reader, so get_string_table_entries reports
    // each entry's metadata too.
    TSharedPtr<FJsonObject> EnumerateEntryMetadata(const UStringTable* Table, const FString& Key, int32& OutCount)
    {
        TSharedPtr<FJsonObject> Meta = MakeShared<FJsonObject>();
        OutCount = 0;
        if (Table)
        {
            int32* CountPtr = &OutCount;
            Table->GetStringTable()->EnumerateMetaData(Key,
                [&Meta, CountPtr](FName MetaId, const FString& Value) -> bool
                {
                    Meta->SetStringField(MetaId.ToString(), Value);
                    ++(*CountPtr);
                    return true; // continue
                });
        }
        return Meta;
    }

    TSharedPtr<FJsonObject> StringTable_NotFound(const FString& Path)
    {
        return mcp_common::MakeErrorReply(FString::Printf(TEXT("StringTable not found: %s"), *Path));
    }

    TSharedPtr<FJsonObject> StringTable_EntryReply(const FString& TablePath, const FString& Key)
    {
        TSharedPtr<FJsonObject> Reply = MakeShared<FJsonObject>();
        Reply->SetStringField(TEXT("string_table_path"), TablePath);
        Reply->SetStringField(TEXT("key"), Key);
        return Reply;
    }

    // When the save failed: message = "<Done> but save failed: <SaveError>".
    void StringTable_AddSaveFailure(const TSharedPtr<FJsonObject>& Reply, bool bSaved, const TCHAR* Done, const FString& SaveError)
    {
        if (!bSaved)
        {
            Reply->SetStringField(TEXT("message"), FString::Printf(TEXT("%s but save failed: %s"), Done, *SaveError));
        }
    }

    // The reply of create_string_table before its outcome: the request, then the table the path holds.
    TSharedPtr<FJsonObject> StringTable_CreatedReply(const FString& Name, const FString& PackagePath, const UStringTable* Table)
    {
        TSharedPtr<FJsonObject> Reply = MakeShared<FJsonObject>();
        Reply->SetStringField(TEXT("name"), Name);
        Reply->SetStringField(TEXT("package_path"), PackagePath);
        Reply->SetStringField(TEXT("asset_path"), Table->GetPathName());
        Reply->SetStringField(TEXT("string_table_path"), Table->GetPathName());
        Reply->SetStringField(TEXT("string_table_id"), Table->GetStringTableId().ToString());
        Reply->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
        Reply->SetNumberField(TEXT("entry_count"), CountSourceStrings(Table));
        return Reply;
    }

    // Shared upsert used by set_string_table_entry.
    // SetSourceString replaces any existing data for the key (true upsert).
    TSharedPtr<FJsonObject> UpsertStringTableEntry(const TSharedPtr<FJsonObject>& Params,
                                                   const TCHAR* TransactionName)
    {
        FString TablePath;
        if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("string_table_path"), TablePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

        FString Key;
        if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("key"), Key, mcp_common::EAllowEmpty::Yes)) { return Missing; }
        // FStringTable::SetSourceString checkf()s a non-empty key, so an empty one would stop the editor:
        // refused here, before the table is loaded or touched.
        if (Key.IsEmpty())
        {
            return mcp_common::MakeErrorReply(TEXT("key is empty: a string table entry needs a non-empty key (the engine asserts on an empty one); nothing was changed"));
        }

        FString SourceString;
        if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("source_string"), SourceString, mcp_common::EAllowEmpty::Yes)) { return Missing; }

        UStringTable* Table = LoadStringTableAt(TablePath);
        if (!Table)
        {
            return StringTable_NotFound(TablePath);
        }

        FScopedTransaction Transaction(FText::FromString(TransactionName));
        Table->Modify();

        // Was the key already present? (for an accurate created vs updated flag)
        FString PreviousValue;
        const bool bExistedBefore = Table->GetStringTable()->GetSourceString(Key, PreviousValue);

#if UE_VERSION_OLDER_THAN(5, 8, 0)
        Table->GetMutableStringTable()->SetSourceString(Key, SourceString); // UE 5.7 entries have no dev notes
#else
        Table->GetMutableStringTable()->SetSourceString(Key, SourceString, FString());
#endif

        Table->MarkPackageDirty();

        FString SaveError;
        const bool bSaved = mcp_common::SaveAssetPackage(Table->GetOutermost(), Table, SaveError);

        // Verify by read-back from the live table.
        FString ReadValue;
        const bool bReadOk = Table->GetStringTable()->GetSourceString(Key, ReadValue);
        const bool bMatches = bReadOk && (ReadValue == SourceString);

        TSharedPtr<FJsonObject> ResultObj = StringTable_EntryReply(TablePath, Key);
        ResultObj->SetStringField(TEXT("source_string"), ReadValue);
        ResultObj->SetBoolField(TEXT("entry_set"), bMatches);
        ResultObj->SetBoolField(TEXT("verified"), bMatches);
        ResultObj->SetBoolField(TEXT("created"), !bExistedBefore);
        ResultObj->SetBoolField(TEXT("updated"), bExistedBefore);
        ResultObj->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
        ResultObj->SetNumberField(TEXT("entry_count"), CountSourceStrings(Table));
        ResultObj->SetBoolField(TEXT("saved"), bSaved);
        StringTable_AddSaveFailure(ResultObj, bSaved, TEXT("Entry set"), SaveError);

        // The verdict is the read-back; the save is reported in saved/message and, by contract, does not fail the call.
        return mcp_common::MakeOutcomeReply(ResultObj, bMatches, bMatches ? FString() : bReadOk
            ? FString::Printf(TEXT("set_string_table_entry: key '%s' reads back \"%s\" after writing the source string."), *Key, *ReadValue)
            : FString::Printf(TEXT("set_string_table_entry: key '%s' is not in the table after writing it."), *Key));
    }

    // Resolve a ULocalizationTarget by name across the engine/game target sets (or a
    // single requested scope). Returns nullptr if not found; OutResolvedScope is only
    // meaningful when a target is returned.
    ULocalizationTarget* FindLocalizationTargetByName(const FString& TargetName, const FString& Scope, FString& OutResolvedScope)
    {
        auto SearchSet = [&TargetName](ULocalizationTargetSet* TargetSet) -> ULocalizationTarget*
        {
            if (!TargetSet)
            {
                return nullptr;
            }
            for (const TObjectPtr<ULocalizationTarget>& Target : TargetSet->TargetObjects)
            {
                if (Target && Target->Settings.Name == TargetName)
                {
                    return Target;
                }
            }
            return nullptr;
        };

        if (Scope != TEXT("game"))
        {
            if (ULocalizationTarget* Found = SearchSet(ULocalizationSettings::GetEngineTargetSet()))
            {
                OutResolvedScope = TEXT("engine");
                return Found;
            }
        }
        if (Scope != TEXT("engine"))
        {
            if (ULocalizationTarget* Found = SearchSet(ULocalizationSettings::GetGameTargetSet()))
            {
                OutResolvedScope = TEXT("game");
                return Found;
            }
        }
        return nullptr;
    }
}

// --------------------------------------------------------------------------- //
// create_string_table
// --------------------------------------------------------------------------- //
// MCP:create_string_table - Creates a UStringTable asset at package_path/name with the given namespace and no entries, then saves it. A string table already there is returned unchanged (namespace not applied, already_exists true, saved false) and nothing is saved; an asset of another class there is an error naming that class. A failed save makes success false with saved=false and save_error, the new table staying in memory; so does a namespace that does not read back as set, or a path that does not load the new table (created false). Returns asset_path, string_table_id, namespace, entry_count, created, saved. Add entries with set_string_table_entry; list them with get_string_table_entries.
//   @param name - Name of the new StringTable asset
//   @param package_path - Target content path, defaults to /Game/StringTables
//   @param namespace - Optional namespace for all entries, defaults to asset name
//   @returns { name: string, package_path: string, asset_path: string, string_table_path: string, string_table_id: string, namespace: string, entry_count: int, created: bool, already_exists: bool, saved: bool, message: string, save_error?: string }
TSharedPtr<FJsonObject> HandleCreateStringTable(const TSharedPtr<FJsonObject>& Params)
{
    FString Name;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("name"), Name, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    FString PackagePath;
    if (!Params->TryGetStringField(TEXT("package_path"), PackagePath))
    {
        PackagePath = TEXT("/Game/StringTables");
    }

    // Optional explicit namespace; default to the asset name for a stable, sensible value.
    FString Namespace;
    const bool bHasNamespace = Params->TryGetStringField(TEXT("namespace"), Namespace);
    if (!bHasNamespace)
    {
        Namespace = Name;
    }

    const FString FullPath = FString::Printf(TEXT("%s/%s"), *PackagePath, *Name);
    if (TSharedPtr<FJsonObject> Invalid = mcp_common::InvalidPackageNameReply(FullPath)) { return Invalid; }

    // Idempotent: a string table already there is returned unchanged and nothing is saved; an asset of any other
    // class there is not the one asked for.
    if (UEditorAssetLibrary::DoesAssetExist(FullPath))
    {
        UStringTable* Existing = LoadStringTableAt(FullPath);
        if (Existing && Existing->GetClass() == UStringTable::StaticClass())
        {
            TSharedPtr<FJsonObject> ExistObj = StringTable_CreatedReply(Name, PackagePath, Existing);
            DataAuthoringUtils::AddAlreadyExistsFlags(ExistObj, TEXT("StringTable"));
            return mcp_common::MakeNoChangeReply(ExistObj, TEXT("StaticLoadObject loaded a UStringTable at that path"));
        }
        return DataAuthoringUtils::OtherClassAtPathReply(FullPath, Existing, UStringTable::StaticClass());
    }

    FString CreateError;
    UStringTable* NewTable = mcp_common::NewAssetInPackage<UStringTable>(FullPath, Name, TEXT("Failed to create UStringTable"), CreateError);
    if (!NewTable)
    {
        return mcp_common::MakeErrorReply(CreateError);
    }

    // Set the namespace shared by all entries in this table.
    NewTable->GetMutableStringTable()->SetNamespace(Namespace);

    FAssetRegistryModule::AssetCreated(NewTable);

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(NewTable->GetOutermost(), NewTable, SaveError);

    // created: the path loads the new table. Its namespace is read back from it.
    const bool bCreated = LoadStringTableAt(FullPath) == NewTable;
    TSharedPtr<FJsonObject> ResultObj = StringTable_CreatedReply(Name, PackagePath, NewTable);
    ResultObj->SetBoolField(TEXT("created"), bCreated);
    ResultObj->SetBoolField(TEXT("already_exists"), false);
    ResultObj->SetStringField(TEXT("message"), bSaved
        ? TEXT("StringTable created and saved to disk")
        : FString::Printf(TEXT("StringTable created but save failed: %s"), *SaveError));
    const FString ReadNamespace = NewTable->GetStringTable()->GetNamespace();
    const FString ReadBackError = !bCreated
        ? FString::Printf(TEXT("create_string_table: '%s' does not load as the new table."), *FullPath)
        : ReadNamespace != Namespace
        ? FString::Printf(TEXT("create_string_table: the new table reads namespace '%s' after setting '%s'."), *ReadNamespace, *Namespace)
        : FString();
    if (!ReadBackError.IsEmpty())
    {
        mcp_common::AddSaveOutcome(ResultObj, bSaved, SaveError);
        return mcp_common::MakeOutcomeReply(ResultObj, false, ReadBackError);
    }

    return mcp_common::MakeSavedReply(ResultObj, bSaved, TEXT("create_string_table"), SaveError);
}

// --------------------------------------------------------------------------- //
// set_string_table_entry  (upsert)
// --------------------------------------------------------------------------- //
// MCP:set_string_table_entry - Set the source string of key in a UStringTable asset loaded by path, adding the entry when the key is new (created=true) or overwriting its source string when it exists (updated=true, its metadata kept), in one undo step, then save the asset. Every call writes and saves, even with the same string; entry_set and verified both mean the read-back matched, and a read-back that does not match makes success false. The key must not be empty: an empty one, which the engine asserts on, is refused before anything changes. A missing table is an error. A failed save, as during PIE, still answers success, with saved=false and a message, and the entry set in memory only. Create the table with create_string_table; list entries with get_string_table_entries; take one out with remove_string_table_entry; per-entry metadata: set_string_table_metadata.
//   @param string_table_path - Asset path of the UStringTable, e.g. "/Game/StringTables/ST_UI".
//   @param key - Entry key, unique within the table and never empty, e.g. "Menu_Play"; an existing key gets the new source string.
//   @param source_string - Source text for the key, e.g. "Play"; an empty string is accepted.
//   @returns { string_table_path: string, key: string, source_string: string, entry_set: bool, verified: bool, created: bool, updated: bool, namespace: string, entry_count: int, saved: bool, message?: string }
TSharedPtr<FJsonObject> HandleSetStringTableEntry(const TSharedPtr<FJsonObject>& Params)
{
    return UpsertStringTableEntry(Params, TEXT("Set String Table Entry"));
}

// --------------------------------------------------------------------------- //
// remove_string_table_entry
// --------------------------------------------------------------------------- //
// MCP:remove_string_table_entry - Remove the entry key, with all its metadata, from a UStringTable asset inside an undo transaction, then mark the asset dirty and save it. Idempotent: a key that is not in the table is already the state asked for, so the call succeeds with removed false and already_absent true and changes and saves nothing. A missing table is an error, and so is a failed save, which keeps the removal in memory, or a key still there when read back. Use remove_string_table_metadata to drop only metadata, set_string_table_entry to add or change an entry, get_string_table_entries to list them.
//   @param string_table_path - Full asset path to the UStringTable
//   @param key - Entry key to remove
//   @returns { string_table_path: string, key: string, removed: bool, existed: bool, already_absent: bool, verified: bool, namespace: string, entry_count: int, saved: bool }
TSharedPtr<FJsonObject> HandleRemoveStringTableEntry(const TSharedPtr<FJsonObject>& Params)
{
    FString TablePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("string_table_path"), TablePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    FString Key;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("key"), Key, mcp_common::EAllowEmpty::Yes)) { return Missing; }

    UStringTable* Table = LoadStringTableAt(TablePath);
    if (!Table)
    {
        return StringTable_NotFound(TablePath);
    }

    FString PreviousValue;
    const bool bExistedBefore = Table->GetStringTable()->GetSourceString(Key, PreviousValue);
    if (!bExistedBefore)
    {
        // The key is already absent, the state the call asks for: nothing changes, so the table
        // is neither dirtied nor saved and no undo entry is recorded.
        TSharedPtr<FJsonObject> ResultObj = StringTable_EntryReply(TablePath, Key);
        ResultObj->SetBoolField(TEXT("removed"), false);
        ResultObj->SetBoolField(TEXT("existed"), false);
        ResultObj->SetBoolField(TEXT("already_absent"), true);
        ResultObj->SetBoolField(TEXT("verified"), !bExistedBefore);
        ResultObj->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
        ResultObj->SetNumberField(TEXT("entry_count"), CountSourceStrings(Table));
        ResultObj->SetBoolField(TEXT("saved"), false);
        return mcp_common::MakeNoChangeReply(ResultObj, TEXT("FStringTable::GetSourceString found no entry for the key"));
    }

    FScopedTransaction Transaction(NSLOCTEXT("UEAgent", "RemoveStringTableEntry", "Remove String Table Entry"));
    Table->Modify();

    Table->GetMutableStringTable()->RemoveSourceString(Key);

    Table->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Table->GetOutermost(), Table, SaveError);

    // Verify by read-back: the key must be gone.
    FString ReadValue;
    const bool bStillPresent = Table->GetStringTable()->GetSourceString(Key, ReadValue);
    const bool bRemoved = !bStillPresent;

    TSharedPtr<FJsonObject> ResultObj = StringTable_EntryReply(TablePath, Key);
    ResultObj->SetBoolField(TEXT("removed"), bRemoved);
    ResultObj->SetBoolField(TEXT("existed"), true);
    ResultObj->SetBoolField(TEXT("already_absent"), false);
    ResultObj->SetBoolField(TEXT("verified"), bRemoved);
    ResultObj->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
    ResultObj->SetNumberField(TEXT("entry_count"), CountSourceStrings(Table));
    StringTable_AddSaveFailure(ResultObj, bSaved, TEXT("Entry removed"), SaveError);
    if (!bRemoved)
    {
        mcp_common::AddSaveOutcome(ResultObj, bSaved, SaveError);
        return mcp_common::MakeOutcomeReply(ResultObj, false, FString::Printf(
            TEXT("remove_string_table_entry: key '%s' is still in %s after RemoveSourceString."), *Key, *TablePath));
    }

    return mcp_common::MakeSavedReply(ResultObj, bSaved, TEXT("remove_string_table_entry"), SaveError);
}

// --------------------------------------------------------------------------- //
// get_string_table_entries
// --------------------------------------------------------------------------- //
// MCP:get_string_table_entries - Lists every entry of a UStringTable asset, or with key only that entry, without changing it. Returns string_table_name, string_table_id, namespace, count and entries, each with key, source (the source string) and its metadata (FStringTable::EnumerateMetaData) as an id to value object with metadata_count; with key, entry_exists says whether the table has it (a missing key is a success with entry_exists=false and no entries). Edit entries with set_string_table_entry and metadata with set_string_table_metadata.
//   @param string_table_path - Full asset path to the UStringTable
//   @param key - Optional entry key: list only that entry and report entry_exists
//   @returns { string_table_path: string, string_table_name: string, string_table_id: string, namespace: string, entries: [{ key: string, source: string, metadata: object, metadata_count: int }], count: int, key?: string, entry_exists?: bool }
TSharedPtr<FJsonObject> HandleGetStringTableEntries(const TSharedPtr<FJsonObject>& Params)
{
    FString TablePath;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("string_table_path"), TablePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    FString FilterKey;
    const bool bHasKey = Params->TryGetStringField(TEXT("key"), FilterKey);

    UStringTable* Table = LoadStringTableAt(TablePath);
    if (!Table)
    {
        return StringTable_NotFound(TablePath);
    }

    TArray<TSharedPtr<FJsonValue>> EntriesArr;
    auto AddEntry = [&EntriesArr, Table](const FString& Key, const FString& Source)
    {
        TSharedPtr<FJsonObject> EntryObj = MakeShared<FJsonObject>();
        EntryObj->SetStringField(TEXT("key"), Key);
        EntryObj->SetStringField(TEXT("source"), Source);
        // Per-entry metadata.
        int32 MetaCount = 0;
        EntryObj->SetObjectField(TEXT("metadata"), EnumerateEntryMetadata(Table, Key, MetaCount));
        EntryObj->SetNumberField(TEXT("metadata_count"), MetaCount);
        EntriesArr.Add(MakeShared<FJsonValueObject>(EntryObj));
    };

    bool bEntryExists = false;
    if (bHasKey)
    {
        FString Source;
        bEntryExists = Table->GetStringTable()->GetSourceString(FilterKey, Source);
        if (bEntryExists)
        {
            AddEntry(FilterKey, Source);
        }
    }
    else
    {
        Table->GetStringTable()->EnumerateSourceStrings(
            [&AddEntry](const FString& Key, const FString& Source) -> bool
            {
                AddEntry(Key, Source);
                return true; // continue enumeration
            });
    }

    TSharedPtr<FJsonObject> ResultObj = MakeShared<FJsonObject>();
    if (bHasKey)
    {
        ResultObj->SetStringField(TEXT("key"), FilterKey);
        ResultObj->SetBoolField(TEXT("entry_exists"), bEntryExists);
    }
    ResultObj->SetStringField(TEXT("string_table_path"), TablePath);
    ResultObj->SetStringField(TEXT("string_table_name"), Table->GetName());
    ResultObj->SetStringField(TEXT("string_table_id"), Table->GetStringTableId().ToString());
    ResultObj->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
    ResultObj->SetArrayField(TEXT("entries"), EntriesArr);
    ResultObj->SetNumberField(TEXT("count"), EntriesArr.Num());

    return mcp_common::MakeOkReply(ResultObj);
}

// --------------------------------------------------------------------------- //
// set_string_table_metadata
// --------------------------------------------------------------------------- //
// MCP:set_string_table_metadata - Set a metadata id->value pair on an existing UStringTable entry (FStringTable::SetMetaData).  Metadata is per-entry localization data (e.g. Comment/Speaker/Context) that the upsert/reader did not expose.  Idempotent (set-to-fixed-value); the entry (key) must already exist.
//   @param string_table_path - Full asset path to the UStringTable.
//   @param key - Entry key the metadata is attached to (must already exist).
//   @param metadata_id - Metadata id (an FName, e.g. 'Comment').
//   @param metadata_value - Metadata value string (may be empty).
//   @returns { string_table_path: string, key: string, metadata_id: string, metadata_value: string, verified: bool, entry_exists: bool, metadata_count: int, namespace: string, saved: bool }
TSharedPtr<FJsonObject> HandleSetStringTableMetadata(const TSharedPtr<FJsonObject>& Params)
{
    FString TablePath, Key, MetaId, MetaValue;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("string_table_path"), TablePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("key"), Key, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("metadata_id"), MetaId)) { return Missing; }
    if (!Params->TryGetStringField(TEXT("metadata_value"), MetaValue))
    {
        return mcp_common::MakeErrorReply(TEXT("Missing required parameter: metadata_value (may be an empty string)"));
    }

    UStringTable* Table = LoadStringTableAt(TablePath);
    if (!Table)
    {
        return StringTable_NotFound(TablePath);
    }

    // Metadata is attached to an entry; require the entry to exist (honest, avoids orphan metadata).
    FString SourceValue;
    if (!Table->GetStringTable()->GetSourceString(Key, SourceValue))
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Entry key '%s' not found; add it with set_string_table_entry first"), *Key));
    }

    FScopedTransaction Transaction(NSLOCTEXT("UEAgent", "SetStringTableMetadata", "Set String Table Metadata"));
    Table->Modify();

    Table->GetMutableStringTable()->SetMetaData(Key, FName(*MetaId), MetaValue);

    Table->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Table->GetOutermost(), Table, SaveError);

    // Verify by read-back from the live table.
    const FString ReadValue = Table->GetStringTable()->GetMetaData(Key, FName(*MetaId));
    const bool bVerified = (ReadValue == MetaValue);
    int32 MetaCount = 0;
    EnumerateEntryMetadata(Table, Key, MetaCount);

    TSharedPtr<FJsonObject> ResultObj = StringTable_EntryReply(TablePath, Key);
    ResultObj->SetStringField(TEXT("metadata_id"), MetaId);
    ResultObj->SetStringField(TEXT("metadata_value"), ReadValue);
    ResultObj->SetBoolField(TEXT("verified"), bVerified);
    ResultObj->SetBoolField(TEXT("entry_exists"), true);
    ResultObj->SetNumberField(TEXT("metadata_count"), MetaCount);
    ResultObj->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
    StringTable_AddSaveFailure(ResultObj, bSaved, TEXT("Metadata set"), SaveError);
    return mcp_common::MakeSavedReply(ResultObj, bSaved, TEXT("set_string_table_metadata"), SaveError);
}

// --------------------------------------------------------------------------- //
// remove_string_table_metadata
// --------------------------------------------------------------------------- //
// MCP:remove_string_table_metadata - Remove a metadata id from a UStringTable entry (FStringTable::RemoveMetaData). Idempotent (no-op if the id is absent). Pairs with set_string_table_metadata; read it back with get_string_table_entries.
//   @param string_table_path - Full asset path to the UStringTable.
//   @param key - Entry key the metadata is attached to.
//   @param metadata_id - Metadata id (an FName, e.g. 'Comment') to remove.
//   @returns { string_table_path: string, key: string, metadata_id: string, existed: bool, removed: bool, still_exists: bool, entry_exists: bool, metadata: object, metadata_count: int, namespace: string, saved: bool }
TSharedPtr<FJsonObject> HandleRemoveStringTableMetadata(const TSharedPtr<FJsonObject>& Params)
{
    FString TablePath, Key, MetaId;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("string_table_path"), TablePath, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("key"), Key, mcp_common::EAllowEmpty::Yes)) { return Missing; }
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("metadata_id"), MetaId)) { return Missing; }

    UStringTable* Table = LoadStringTableAt(TablePath);
    if (!Table)
    {
        return StringTable_NotFound(TablePath);
    }

    // Metadata is attached to an entry; require the entry to exist (honest, avoids orphan metadata).
    FString SourceValue;
    if (!Table->GetStringTable()->GetSourceString(Key, SourceValue))
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Entry key '%s' not found"), *Key));
    }

    const bool bExisted = !Table->GetStringTable()->GetMetaData(FTextKey(Key), FName(*MetaId)).IsEmpty();

    FScopedTransaction Transaction(NSLOCTEXT("UEAgent", "RemoveStringTableMetadata", "Remove String Table Metadata"));
    Table->Modify();

    Table->GetMutableStringTable()->RemoveMetaData(FTextKey(Key), FName(*MetaId));

    Table->MarkPackageDirty();

    FString SaveError;
    const bool bSaved = mcp_common::SaveAssetPackage(Table->GetOutermost(), Table, SaveError);

    // Verify by read-back from the live table.
    const bool bStillExists = !Table->GetStringTable()->GetMetaData(FTextKey(Key), FName(*MetaId)).IsEmpty();
    const bool bRemoved = bExisted && !bStillExists;

    int32 MetaCount = 0;
    TSharedPtr<FJsonObject> Meta = EnumerateEntryMetadata(Table, Key, MetaCount);

    TSharedPtr<FJsonObject> ResultObj = StringTable_EntryReply(TablePath, Key);
    ResultObj->SetStringField(TEXT("metadata_id"), MetaId);
    ResultObj->SetBoolField(TEXT("existed"), bExisted);
    ResultObj->SetBoolField(TEXT("removed"), bRemoved);
    ResultObj->SetBoolField(TEXT("still_exists"), bStillExists);
    ResultObj->SetBoolField(TEXT("entry_exists"), true);
    ResultObj->SetObjectField(TEXT("metadata"), Meta);
    ResultObj->SetNumberField(TEXT("metadata_count"), MetaCount);
    ResultObj->SetStringField(TEXT("namespace"), Table->GetStringTable()->GetNamespace());
    StringTable_AddSaveFailure(ResultObj, bSaved, TEXT("Metadata removed"), SaveError);
    return mcp_common::MakeSavedReply(ResultObj, bSaved, TEXT("remove_string_table_metadata"), SaveError);
}

// Culture read/write — FInternationalization, Core module.

// ---------------------------------------------------------------------------
// set_active_culture
// ---------------------------------------------------------------------------
// MCP:set_active_culture - Switch the running editor's current culture, language and locale together to one culture (FInternationalization::SetCurrentCulture), clearing any per-asset-group culture: localized text across the editor and PIE re-resolves to that language where translations exist, and numbers and dates format in its locale. It lasts for this editor session only; nothing is saved to config and there is no undo. Use it to preview localized text or string table entries in another language; check a name and see the current culture first with get_culture_info. Setting the culture that is already active changes nothing and succeeds. A culture name the engine does not know is an error and the culture stays as it was.
//   @param culture_name - Required culture identifier as an IETF language tag, e.g. "en", "es-ES", "ja"; get_culture_info tells whether a name is known.
//   @returns { culture_name: string, success: bool }
TSharedPtr<FJsonObject> HandleSetActiveCulture(const TSharedPtr<FJsonObject>& Params)
{
    FString CultureName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("culture_name"), CultureName)) { return Missing; }

    const bool bSuccess = FInternationalization::Get().SetCurrentCulture(CultureName);
    if (!bSuccess)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Unknown or unsupported culture: %s"), *CultureName));
    }

    TSharedPtr<FJsonObject> ResultObj = MakeShared<FJsonObject>();
    ResultObj->SetStringField(TEXT("culture_name"), CultureName);
    ResultObj->SetBoolField(TEXT("success"), bSuccess);
    // The verdict measured above is the verdict EMITTED. A hardcoded success:true
    // from MakeOkReply would hide it, and callers only check that flag.
    return mcp_common::MakeOutcomeReply(ResultObj, bSuccess,
        bSuccess ? FString() : mcp_common::MeasuredOutcomeError(TEXT("set_active_culture"), TEXT("bSuccess")));
}

// ---------------------------------------------------------------------------
// get_culture_info
// ---------------------------------------------------------------------------
// MCP:get_culture_info - Look up a culture by name, or with no name read the editor's current active culture/locale (FInternationalization::GetCurrentCulture), without switching the active one (FInternationalization::GetCulture). is_active says whether the reported culture is the current one. An unknown name is a success with found=false.
//   @param culture_name - Optional culture identifier, e.g. "en", "es-ES", "ja"; omitted or empty reports the current active culture.
//   @returns { culture_name: string, found: bool, is_active: bool, display_name?: string, native_name?: string, iso_two_letter_name?: string }
TSharedPtr<FJsonObject> HandleGetCultureInfo(const TSharedPtr<FJsonObject>& Params)
{
    FString CultureName;
    Params->TryGetStringField(TEXT("culture_name"), CultureName);
    CultureName.TrimStartAndEndInline();

    FInternationalization& I18N = FInternationalization::Get();
    const FCultureRef Current = I18N.GetCurrentCulture();
    const FCulturePtr Culture = CultureName.IsEmpty() ? FCulturePtr(Current) : I18N.GetCulture(CultureName);

    TSharedPtr<FJsonObject> ResultObj = MakeShared<FJsonObject>();
    ResultObj->SetStringField(TEXT("culture_name"), CultureName.IsEmpty() ? Current->GetName() : CultureName);
    ResultObj->SetBoolField(TEXT("found"), Culture.IsValid());
    ResultObj->SetBoolField(TEXT("is_active"), Culture.IsValid() && Culture->GetName() == Current->GetName());
    if (Culture.IsValid())
    {
        ResultObj->SetStringField(TEXT("display_name"), Culture->GetDisplayName());
        ResultObj->SetStringField(TEXT("native_name"), Culture->GetNativeName());
        ResultObj->SetStringField(TEXT("iso_two_letter_name"), Culture->GetTwoLetterISOLanguageName());
    }
    return mcp_common::MakeOkReply(ResultObj);
}

// ---------------------------------------------------------------------------
// list_localization_targets
// ---------------------------------------------------------------------------
// Localization target pipeline (gather/compile) -- Localization module.
// Drives the same ULocalizationTarget config generation + UGatherTextCommandlet used by the Localization
// Dashboard, run in-process (Execute() is the documented embedded-caller entry point) rather than spawning
// an external UAT/editor process.

// MCP:list_localization_targets - List the localization targets configured in the Localization Dashboard (ULocalizationSettings engine and game target sets) without changing anything, each with its scope, native culture and supported cultures. It is the first step of the localization pipeline: pass a name to gather_text_for_target, then compile_text_for_target, and preview a supported culture with set_active_culture. For one culture's details use get_culture_info; for string tables use get_string_table_entries. A project with no targets is a success with targets_count 0; a scope other than engine, game or all is an error.
//   @param scope - "engine", "game" or "all" (default all), case ignored: which target set to list. Project targets such as "Game" live in the game set.
//   @returns { scope: string, targets: [{ name: string, scope: string, native_culture: string, supported_cultures: string[] }], targets_count: int }
TSharedPtr<FJsonObject> HandleListLocalizationTargets(const TSharedPtr<FJsonObject>& Params)
{
    FString Scope;
    if (!Params->TryGetStringField(TEXT("scope"), Scope) || Scope.IsEmpty())
    {
        Scope = TEXT("all");
    }
    if (Scope != TEXT("engine") && Scope != TEXT("game") && Scope != TEXT("all"))
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Invalid scope '%s'; expected 'engine', 'game', or 'all'"), *Scope));
    }

    TArray<TSharedPtr<FJsonValue>> TargetsArr;

    auto AppendTargetSet = [&TargetsArr](ULocalizationTargetSet* TargetSet, const TCHAR* ScopeName)
    {
        if (!TargetSet)
        {
            return;
        }
        for (const TObjectPtr<ULocalizationTarget>& Target : TargetSet->TargetObjects)
        {
            if (!Target)
            {
                continue;
            }
            const FLocalizationTargetSettings& Settings = Target->Settings;

            TArray<TSharedPtr<FJsonValue>> CulturesArr;
            for (const FCultureStatistics& Stat : Settings.SupportedCulturesStatistics)
            {
                CulturesArr.Add(MakeShared<FJsonValueString>(Stat.CultureName));
            }

            FString NativeCulture;
            if (Settings.SupportedCulturesStatistics.IsValidIndex(Settings.NativeCultureIndex))
            {
                NativeCulture = Settings.SupportedCulturesStatistics[Settings.NativeCultureIndex].CultureName;
            }

            TSharedPtr<FJsonObject> TargetObj = MakeShared<FJsonObject>();
            TargetObj->SetStringField(TEXT("name"), Settings.Name);
            TargetObj->SetStringField(TEXT("scope"), ScopeName);
            TargetObj->SetStringField(TEXT("native_culture"), NativeCulture);
            TargetObj->SetArrayField(TEXT("supported_cultures"), CulturesArr);
            TargetsArr.Add(MakeShared<FJsonValueObject>(TargetObj));
        }
    };

    if (Scope == TEXT("engine") || Scope == TEXT("all"))
    {
        AppendTargetSet(ULocalizationSettings::GetEngineTargetSet(), TEXT("engine"));
    }
    if (Scope == TEXT("game") || Scope == TEXT("all"))
    {
        AppendTargetSet(ULocalizationSettings::GetGameTargetSet(), TEXT("game"));
    }

    TSharedPtr<FJsonObject> ResultObj = MakeShared<FJsonObject>();
    ResultObj->SetStringField(TEXT("scope"), Scope);
    ResultObj->SetArrayField(TEXT("targets"), TargetsArr);
    ResultObj->SetNumberField(TEXT("targets_count"), TargetsArr.Num());
    return mcp_common::MakeOkReply(ResultObj);
}

// ---------------------------------------------------------------------------
// gather_text_for_target
// ---------------------------------------------------------------------------
// MCP:gather_text_for_target - Gather the localizable text of a localization target into its manifest and archive files (Content/Localization/<target>/ for a game target), the same pipeline as the Localization Dashboard's Gather Text button: it writes the target's GatherText config file (through source control when enabled) and runs the GatherText commandlet in-process, which blocks the editor until it finishes. The manifest is regenerated from the current sources, so text no longer in the project drops out of it; translations already in the archives are kept for text that remains. No undo step. Run it before compile_text_for_target, which builds the runtime .locres files; find target names with list_localization_targets. An unknown target, or a config file that cannot be written, is an error before anything runs; a non-zero commandlet exit code is success=false with exit_code (details in the Output Log). Repeating it gathers again from the current sources.
//   @param target_name - Exact target name as list_localization_targets returns it, e.g. "Game".
//   @param scope - "engine" or "game", case ignored, to pick between same-named targets; omitted (or any other value) searches the engine set first, then the game set.
//   @returns { target_name: string, scope: string, config_path: string, config_written: bool, exit_code: int, success: bool, message: string }
TSharedPtr<FJsonObject> HandleGatherTextForTarget(const TSharedPtr<FJsonObject>& Params)
{
    FString TargetName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_name"), TargetName)) { return Missing; }
    FString Scope;
    Params->TryGetStringField(TEXT("scope"), Scope);

    FString ResolvedScope;
    ULocalizationTarget* Target = FindLocalizationTargetByName(TargetName, Scope, ResolvedScope);
    if (!Target)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Localization target not found: %s"), *TargetName));
    }

    FLocalizationConfigurationScript Script = LocalizationConfigurationScript::GenerateGatherTextConfigFile(Target);
    const FString ConfigPath = LocalizationConfigurationScript::GetGatherTextConfigPath(Target);
    const bool bWritten = Script.WriteWithSCC(ConfigPath);
    if (!bWritten)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Failed to write gather-text config to %s"), *ConfigPath));
    }

    const FString CommandletParams = FString::Printf(TEXT("-config=\"%s\" -Unattended"), *ConfigPath);
    UGatherTextCommandlet* Commandlet = NewObject<UGatherTextCommandlet>(GetTransientPackage());
    const int32 ExitCode = Commandlet->Execute(CommandletParams, nullptr);

    TSharedPtr<FJsonObject> ResultObj = MakeShared<FJsonObject>();
    ResultObj->SetStringField(TEXT("target_name"), TargetName);
    ResultObj->SetStringField(TEXT("scope"), ResolvedScope);
    ResultObj->SetStringField(TEXT("config_path"), ConfigPath);
    ResultObj->SetBoolField(TEXT("config_written"), bWritten);
    ResultObj->SetNumberField(TEXT("exit_code"), ExitCode);
    ResultObj->SetBoolField(TEXT("success"), ExitCode == 0);
    ResultObj->SetStringField(TEXT("message"), ExitCode == 0
        ? TEXT("Text gathered into the target's manifest/archive files")
        : FString::Printf(TEXT("GatherText commandlet exited with code %d (see Output Log for details)"), ExitCode));

    // The verdict measured above is the verdict EMITTED. A hardcoded success:true
    // from MakeOkReply would hide it, and callers only check that flag.
    return mcp_common::MakeOutcomeReply(ResultObj, ExitCode == 0,
        ExitCode == 0 ? FString() : mcp_common::MeasuredOutcomeError(TEXT("gather_text_for_target"), TEXT("ExitCode == 0")));
}

// ---------------------------------------------------------------------------
// compile_text_for_target
// ---------------------------------------------------------------------------
// MCP:compile_text_for_target - Compile a localization target's archives into runtime LocRes/LocMeta binaries, by generating its CompileText commandlet config (LocalizationConfigurationScript::GenerateCompileTextConfigFile) and running it in-process (UGatherTextCommandlet::Execute) -- the same pipeline the Localization Dashboard's "Compile Text" button drives. Run gather_text_for_target first so the archives are up to date.
//   @param target_name - Required. Target name, as listed by list_localization_targets.
//   @param scope - Optional: "engine" | "game". Disambiguates a same-named target in both sets; defaults to searching both.
//   @param culture_name - Optional. Restrict compilation to a single supported culture; omit to compile every supported culture.
//   @returns { target_name: string, scope: string, culture_name: string, config_path: string, config_written: bool, exit_code: int, success: bool, message: string }
TSharedPtr<FJsonObject> HandleCompileTextForTarget(const TSharedPtr<FJsonObject>& Params)
{
    FString TargetName;
    if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("target_name"), TargetName)) { return Missing; }
    FString Scope;
    Params->TryGetStringField(TEXT("scope"), Scope);
    FString CultureName;
    const bool bHasCulture = Params->TryGetStringField(TEXT("culture_name"), CultureName) && !CultureName.IsEmpty();

    FString ResolvedScope;
    ULocalizationTarget* Target = FindLocalizationTargetByName(TargetName, Scope, ResolvedScope);
    if (!Target)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Localization target not found: %s"), *TargetName));
    }

    const TOptional<FString> CultureOpt = bHasCulture ? TOptional<FString>(CultureName) : TOptional<FString>();

    FLocalizationConfigurationScript Script = LocalizationConfigurationScript::GenerateCompileTextConfigFile(Target, CultureOpt);
    const FString ConfigPath = LocalizationConfigurationScript::GetCompileTextConfigPath(Target, CultureOpt);
    const bool bWritten = Script.WriteWithSCC(ConfigPath);
    if (!bWritten)
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Failed to write compile-text config to %s"), *ConfigPath));
    }

    const FString CommandletParams = FString::Printf(TEXT("-config=\"%s\" -Unattended"), *ConfigPath);
    UGatherTextCommandlet* Commandlet = NewObject<UGatherTextCommandlet>(GetTransientPackage());
    const int32 ExitCode = Commandlet->Execute(CommandletParams, nullptr);

    TSharedPtr<FJsonObject> ResultObj = MakeShared<FJsonObject>();
    ResultObj->SetStringField(TEXT("target_name"), TargetName);
    ResultObj->SetStringField(TEXT("scope"), ResolvedScope);
    ResultObj->SetStringField(TEXT("culture_name"), bHasCulture ? CultureName : TEXT(""));
    ResultObj->SetStringField(TEXT("config_path"), ConfigPath);
    ResultObj->SetBoolField(TEXT("config_written"), bWritten);
    ResultObj->SetNumberField(TEXT("exit_code"), ExitCode);
    ResultObj->SetBoolField(TEXT("success"), ExitCode == 0);
    ResultObj->SetStringField(TEXT("message"), ExitCode == 0
        ? TEXT("Text compiled to LocRes/LocMeta binaries")
        : FString::Printf(TEXT("GatherText commandlet (compile step) exited with code %d (see Output Log for details)"), ExitCode));

    // The verdict measured above is the verdict EMITTED. A hardcoded success:true
    // from MakeOkReply would hide it, and callers only check that flag.
    return mcp_common::MakeOutcomeReply(ResultObj, ExitCode == 0,
        ExitCode == 0 ? FString() : mcp_common::MeasuredOutcomeError(TEXT("compile_text_for_target"), TEXT("ExitCode == 0")));
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("compile_text_for_target"), &HandleCompileTextForTarget },
    { TEXT("create_string_table"), &HandleCreateStringTable },
    { TEXT("gather_text_for_target"), &HandleGatherTextForTarget },
    { TEXT("get_culture_info"), &HandleGetCultureInfo },
    { TEXT("get_string_table_entries"), &HandleGetStringTableEntries },
    { TEXT("list_localization_targets"), &HandleListLocalizationTargets },
    { TEXT("remove_string_table_entry"), &HandleRemoveStringTableEntry },
    { TEXT("remove_string_table_metadata"), &HandleRemoveStringTableMetadata },
    { TEXT("set_active_culture"), &HandleSetActiveCulture },
    { TEXT("set_string_table_entry"), &HandleSetStringTableEntry },
    { TEXT("set_string_table_metadata"), &HandleSetStringTableMetadata },
};
} // namespace UEAgentStringTableCommands
