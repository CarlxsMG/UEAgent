// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"

// flush_async_loading
#include "UObject/UObjectGlobals.h"

/**
 * Pipeline commands.
 *
 * All commands are headless-safe and perform real reads/effects:
 *   - flush_async_loading      : ::FlushAsyncLoading() + async-package counts.
 */
namespace UEAgentPipelineCommands
{

// MCP-DOMAIN: Export

// ---------------------------------------------------------------------------
// flush_async_loading
// ---------------------------------------------------------------------------
// MCP:flush_async_loading - Block until all in-flight async package loads finish (::FlushAsyncLoading). success (flushed) is the async package count re-read after the flush being 0.
//   @returns { flushed, async_packages_before, async_packages_after, packages_flushed }
TSharedPtr<FJsonObject> HandleFlushAsyncLoading(const TSharedPtr<FJsonObject>& Params)
{
    const int32 PackagesBefore = GetNumAsyncPackages();

    // Block until all in-flight async package loads complete (real engine call).
    ::FlushAsyncLoading();

    // Re-read: the flush is done when no async package is left in flight.
    const int32 PackagesAfter = GetNumAsyncPackages();
    const bool bFlushed = PackagesAfter == 0;

    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    Data->SetBoolField(TEXT("flushed"), bFlushed);
    Data->SetNumberField(TEXT("async_packages_before"), PackagesBefore);
    Data->SetNumberField(TEXT("async_packages_after"), PackagesAfter);
    Data->SetNumberField(TEXT("packages_flushed"), FMath::Max(0, PackagesBefore - PackagesAfter));

    return mcp_common::MakeOutcomeReply(Data, bFlushed, bFlushed ? FString() : FString::Printf(
        TEXT("flush_async_loading: %d async package(s) still in flight after FlushAsyncLoading."), PackagesAfter));
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("flush_async_loading"), &HandleFlushAsyncLoading },
};
} // namespace UEAgentPipelineCommands
