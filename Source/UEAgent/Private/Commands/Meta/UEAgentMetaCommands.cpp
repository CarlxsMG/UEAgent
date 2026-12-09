// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"
#include "UEAgentBridge.h"
#include "Editor.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

// Bridge-control-flow commands (`execute_batch`): they touch no engine subsystem, they run other commands
// through the bridge's own dispatch.
namespace UEAgentMetaCommands
{

// MCP-DOMAIN: Meta

// MCP:execute_batch - Run SEVERAL commands back-to-back inside the SAME game-thread pass, with no intermediate MCP round-trips -- the way to cut N calls to 1 when you are authoring in bulk. Any command the bridge dispatches can go in the list. By default every item runs even if an earlier one failed, and each result is reported individually; set stop_on_error to abort at the first failure, and transaction to make the whole run a single undo step. success is true only when every item ran and succeeded: any failed item fails the call (failed_count says how many), with every item's result still listed.
//   @param commands [array!] - [{command_type: string, params?: object}, ...] (required, non-empty)
//   @param stop_on_error [bool] - Stop after the first failing sub-command (default false)
//   @param transaction [bool] - Wrap the whole run in one undo transaction, so a single undo reverts all of it (begin_transaction / end_transaction). When stop_on_error trips on an error, cancel_transaction closes it instead and rolls back what the run had recorded, items reported ok included: transaction_rolled_back says whether it did. A begin_transaction that fails is an error and no item runs; transaction_recorded is end_transaction's own recorded flag. Default false.
//   @returns { success: bool, error?: string, results: [{index: int, command_type: string, ok: bool, payload?: any, error?: string}], failed_count: int, stopped_early: bool, transaction_rolled_back?: bool (with transaction, when stop_on_error tripped), transaction_recorded?: bool (with transaction, otherwise) }
TSharedPtr<FJsonObject> HandleBatch(const TSharedPtr<FJsonObject>& Params)
{
    // Every item runs through UUEAgentBridge::DispatchSingleCommand, on this thread and in this pass: never
    // through the queue, which is drained by the very call stack that runs the batch.
    UUEAgentBridge* Bridge = GEditor ? GEditor->GetEditorSubsystem<UUEAgentBridge>() : nullptr;
    if (!Bridge)
    {
        return mcp_common::MakeErrorReply(TEXT("execute_batch: the MCP bridge is not running"));
    }

    const TArray<TSharedPtr<FJsonValue>>* CommandsArray = nullptr;
    if (!Params.IsValid() || !Params->TryGetArrayField(TEXT("commands"), CommandsArray) || !CommandsArray || CommandsArray->Num() == 0)
    {
        return mcp_common::MakeErrorReply(TEXT("execute_batch requires a non-empty 'commands' array"));
    }

    bool bStopOnError = false;
    Params->TryGetBoolField(TEXT("stop_on_error"), bStopOnError);
    bool bTransaction = false;
    Params->TryGetBoolField(TEXT("transaction"), bTransaction);

    if (bTransaction)
    {
        TSharedPtr<FJsonObject> BeginParams = MakeShared<FJsonObject>();
        BeginParams->SetStringField(TEXT("description"), TEXT("MCP batch"));
        // The batch's own transaction, not a call of the agent's: the tool permissions judge the items, not this.
        TGuardValue<int32> Exempt(Bridge->PolicyExemptDepth, Bridge->PolicyExemptDepth + 1);
        const TSharedPtr<FJsonObject> Begun = Bridge->DispatchSingleCommand(TEXT("begin_transaction"), BeginParams);
        FString BeginStatus;
        if (!Begun.IsValid() || !Begun->TryGetStringField(TEXT("status"), BeginStatus) || BeginStatus != TEXT("success"))
        {
            FString BeginError = TEXT("unknown error");
            if (Begun.IsValid())
            {
                Begun->TryGetStringField(TEXT("error"), BeginError);
            }
            return mcp_common::MakeErrorReply(FString::Printf(
                TEXT("execute_batch: begin_transaction failed (%s); no item ran"), *BeginError));
        }
    }

    TArray<TSharedPtr<FJsonValue>> ResultsArray;
    bool bStoppedEarly = false;
    int32 FailedCount = 0;

    for (int32 Index = 0; Index < CommandsArray->Num(); ++Index)
    {
        const TSharedPtr<FJsonObject> Item = (*CommandsArray)[Index].IsValid() ? (*CommandsArray)[Index]->AsObject() : nullptr;
        TSharedPtr<FJsonObject> ItemResult = MakeShared<FJsonObject>();
        ItemResult->SetNumberField(TEXT("index"), Index);

        FString SubCommandType;
        if (!Item.IsValid() || !Item->TryGetStringField(TEXT("command_type"), SubCommandType) || SubCommandType.IsEmpty())
        {
            ++FailedCount;
            ItemResult->SetStringField(TEXT("command_type"), FString());
            ItemResult->SetBoolField(TEXT("ok"), false);
            ItemResult->SetStringField(TEXT("error"), TEXT("batch item missing required string field 'command_type'"));
            ResultsArray.Add(MakeShared<FJsonValueObject>(ItemResult));
            if (bStopOnError) { bStoppedEarly = true; break; }
            continue;
        }

        ItemResult->SetStringField(TEXT("command_type"), SubCommandType);

        // Disallow nesting: a batch item recursing into another batch adds nothing (its
        // sub-items would run in this same pass anyway) and complicates stop_on_error /
        // transaction semantics for no benefit.
        if (SubCommandType == TEXT("execute_batch"))
        {
            ++FailedCount;
            ItemResult->SetBoolField(TEXT("ok"), false);
            ItemResult->SetStringField(TEXT("error"), TEXT("nested execute_batch is not supported"));
            ResultsArray.Add(MakeShared<FJsonValueObject>(ItemResult));
            if (bStopOnError) { bStoppedEarly = true; break; }
            continue;
        }

        const TSharedPtr<FJsonObject>* SubParamsPtr = nullptr;
        TSharedPtr<FJsonObject> SubParams;
        if (Item->TryGetObjectField(TEXT("params"), SubParamsPtr) && SubParamsPtr && SubParamsPtr->IsValid())
        {
            SubParams = *SubParamsPtr;
        }
        else
        {
            SubParams = MakeShared<FJsonObject>();
        }

        const TSharedPtr<FJsonObject> SubResponse = Bridge->DispatchSingleCommand(SubCommandType, SubParams);
        FString Status;
        const bool bItemOk = SubResponse.IsValid() && SubResponse->TryGetStringField(TEXT("status"), Status) && Status == TEXT("success");
        ItemResult->SetBoolField(TEXT("ok"), bItemOk);

        if (bItemOk)
        {
            const TSharedPtr<FJsonValue> Payload = SubResponse->TryGetField(TEXT("result"));
            if (Payload.IsValid())
            {
                ItemResult->SetField(TEXT("payload"), Payload);
            }
        }
        else
        {
            ++FailedCount;
            FString ErrorMessage = TEXT("unknown error");
            if (SubResponse.IsValid())
            {
                SubResponse->TryGetStringField(TEXT("error"), ErrorMessage);
            }
            ItemResult->SetStringField(TEXT("error"), ErrorMessage);
        }

        ResultsArray.Add(MakeShared<FJsonValueObject>(ItemResult));

        if (!bItemOk && bStopOnError)
        {
            bStoppedEarly = true;
            break;
        }
    }

    TSharedPtr<FJsonObject> Result = MakeShared<FJsonObject>();
    if (bTransaction)
    {
        TGuardValue<int32> Exempt(Bridge->PolicyExemptDepth, Bridge->PolicyExemptDepth + 1);
        TSharedPtr<FJsonObject> EmptyParams = MakeShared<FJsonObject>();
        if (bStoppedEarly && FailedCount > 0)
        {
            // cancel_transaction rolls back what the run recorded: the items reported ok above are reverted too.
            const TSharedPtr<FJsonObject> Cancelled = Bridge->DispatchSingleCommand(TEXT("cancel_transaction"), EmptyParams);
            // The outer envelope: {status, result: {rolled_back, ...}}.
            bool bRolledBack = false;
            const TSharedPtr<FJsonObject>* CancelResult = nullptr;
            if (Cancelled.IsValid() && Cancelled->TryGetObjectField(TEXT("result"), CancelResult) && CancelResult && CancelResult->IsValid())
            {
                (*CancelResult)->TryGetBoolField(TEXT("rolled_back"), bRolledBack);
            }
            Result->SetBoolField(TEXT("transaction_rolled_back"), bRolledBack);
        }
        else
        {
            // The same envelope: {status, result: {recorded, ...}}. recorded false is end_transaction's own verdict
            // (no undo entry, its note says why); a failed end_transaction recorded nothing either.
            const TSharedPtr<FJsonObject> Ended = Bridge->DispatchSingleCommand(TEXT("end_transaction"), EmptyParams);
            bool bRecorded = false;
            const TSharedPtr<FJsonObject>* EndResult = nullptr;
            if (Ended.IsValid() && Ended->TryGetObjectField(TEXT("result"), EndResult) && EndResult && EndResult->IsValid())
            {
                (*EndResult)->TryGetBoolField(TEXT("recorded"), bRecorded);
            }
            Result->SetBoolField(TEXT("transaction_recorded"), bRecorded);
        }
    }

    // The batch's outcome is its items': each one's status was read from its own reply above.
    const bool bAllOk = FailedCount == 0;
    Result->SetBoolField(TEXT("success"), bAllOk);
    if (!bAllOk)
    {
        Result->SetStringField(TEXT("error"), FString::Printf(
            TEXT("execute_batch: %d of %d item(s) failed%s; read results[] for each item's error"),
            FailedCount, CommandsArray->Num(), bStoppedEarly ? TEXT(" and the run stopped at the first one") : TEXT("")));
    }
    Result->SetArrayField(TEXT("results"), ResultsArray);
    Result->SetNumberField(TEXT("failed_count"), FailedCount);
    Result->SetBoolField(TEXT("stopped_early"), bStoppedEarly);
    return Result;
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("execute_batch"), &HandleBatch },
};
} // namespace UEAgentMetaCommands
