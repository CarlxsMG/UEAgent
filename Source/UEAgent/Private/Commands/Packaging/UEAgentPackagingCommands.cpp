// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"

#include "Misc/MonitoredProcess.h"   // FSerializedUATProcess / FMonitoredProcess (Core)
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"

/**
 * Project packaging commands (BuildCookRun via UAT), driven from inside a running editor.
 *
 * Why FSerializedUATProcess (Core, MonitoredProcess.h) directly, not IUATHelperModule:
 * IUATHelperModule::CreateUatTask is the Editor menu's own wrapper -- it drives Slate
 * notifications, EditorAnalytics, and the "PackagingResults" message log, none of which
 * an MCP client can observe. FSerializedUATProcess is what CreateUatTask itself launches
 * underneath; using it directly (with our own OnOutput/OnCompleted/OnCanceled/OnLaunchFailed
 * bindings) gives an honest, pollable job state without any UI dependency.
 *
 * Honest-headless: UAT is a real external process (RunUAT.bat/.sh) that can take
 * minutes (it invokes UBT to -build the target, then cooks). start_package_build never
 * blocks on completion -- it launches and returns immediately with build_started/build_async;
 * the client polls get_package_build_status for progress/outcome. Only one build runs at a
 * time (FSerializedUATProcess itself serializes concurrent UAT invocations process-wide).
 *
 * Game-thread rule: the process's OnOutput/OnCompleted/OnCanceled/OnLaunchFailed delegates
 * fire from FMonitoredProcess's own worker thread (see MonitoredProcess.cpp TickInternal),
 * NOT the game thread. All they do here is write into FCriticalSection-guarded state; no
 * UObject/engine API is touched off the game thread.
 */
namespace UEAgentPackagingCommands
{

// MCP-DOMAIN: Packaging

// The single in-flight (or most recently finished) UAT job. Only one build can run at a time; starting a
// new one while a prior one is still running is refused honestly rather than silently queued
// (FSerializedUATProcess would serialize them at the process level, but that would make status-polling
// ambiguous about which job is being reported). ~FMonitoredProcess() cancels and waits for a process still
// running, so the job is released before the engine exits.
struct FPackageBuildJob
{
    TSharedPtr<FSerializedUATProcess> Process;
    FString Platform;
    FString Configuration;
    FString CommandLine;
    FDateTime StartTime;

    FCriticalSection StateLock;
    FString OutputTail;          // rolling buffer, capped
    bool bFinished = false;
    bool bCanceled = false;
    bool bLaunchFailed = false;
    int32 ExitCode = 0;
    FDateTime EndTime;
};
static TSharedPtr<FPackageBuildJob> CurrentJob;
static const FDelegateHandle ReleaseJobAtExit = FCoreDelegates::OnPreExit.AddLambda([] { CurrentJob.Reset(); });

namespace
{
    // Caps the rolling output buffer kept per job so a long UAT run doesn't grow unbounded.
    constexpr int32 MaxOutputTailChars = 16384;

    void AppendOutputTail(FString& Tail, const FString& Line)
    {
        Tail += Line;
        Tail += TEXT("\n");
        if (Tail.Len() > MaxOutputTailChars)
        {
            Tail = Tail.Right(MaxOutputTailChars);
        }
    }
}

// ---------------------------------------------------------------------------
// start_package_build
// ---------------------------------------------------------------------------
// MCP:start_package_build - Starts an asynchronous project package build (BuildCookRun) via UAT (FSerializedUATProcess), for the current .uproject. Runs RunUAT BuildCookRun -project=<this project> -noP4 -utf8output -platform=<platform> -clientconfig=<configuration> -cook -allmaps -build -stage -pak -archive -archivedirectory=<dir>. This is a real external process that can take minutes (it builds the target, then cooks); the call returns immediately once launched -- poll get_package_build_status for progress/outcome. build_started is read back from the launch (Launch's return and the job's launch-failed flag): a launch that fails is an error, while the build's own outcome is not verifiable here. Refuses to start a second build while one is already in flight: an error with already_running true, not silently queued.
//   @param platform - Optional target platform (UAT platform name, e.g. "Win64"). Defaults to "Win64".
//   @param configuration - Optional build configuration ("Debug"|"DebugGame"|"Development"|"Test"|"Shipping"). Defaults to "Development".
//   @param archive_directory - Optional output directory for the archived build. Defaults to <ProjectSavedDir>/Packages/<platform>.
//   @param extra_args - Optional raw extra UAT arguments appended verbatim (e.g. "-distribution -iostore").
//   @returns { build_started: bool, already_running: bool, platform: string, configuration: string, archive_directory: string, command_line: string, note: string }
TSharedPtr<FJsonObject> HandleStartPackageBuild(const TSharedPtr<FJsonObject>& Params)
{
    if (CurrentJob.IsValid())
    {
        FScopeLock Lock(&CurrentJob->StateLock);
        if (!CurrentJob->bFinished)
        {
            TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
            Data->SetBoolField(TEXT("build_started"), false);
            Data->SetBoolField(TEXT("already_running"), true);
            Data->SetStringField(TEXT("platform"), CurrentJob->Platform);
            Data->SetStringField(TEXT("configuration"), CurrentJob->Configuration);
            Data->SetStringField(TEXT("note"),
                TEXT("A package build is already in progress; poll get_package_build_status or cancel_package_build it first."));
            return mcp_common::MakeOutcomeReply(Data, false,
                TEXT("start_package_build: a package build is already in progress; nothing was started (poll get_package_build_status or cancel_package_build it first)"));
        }
    }

    FString Platform;
    if (!Params->TryGetStringField(TEXT("platform"), Platform) || Platform.IsEmpty())
    {
        Platform = TEXT("Win64");
    }
    FString Configuration;
    if (!Params->TryGetStringField(TEXT("configuration"), Configuration) || Configuration.IsEmpty())
    {
        Configuration = TEXT("Development");
    }
    FString ArchiveDirectory;
    if (!Params->TryGetStringField(TEXT("archive_directory"), ArchiveDirectory) || ArchiveDirectory.IsEmpty())
    {
        ArchiveDirectory = FPaths::ProjectSavedDir() / TEXT("Packages") / Platform;
    }
    FString ExtraArgs;
    Params->TryGetStringField(TEXT("extra_args"), ExtraArgs);

    const FString UatPath = FSerializedUATProcess::GetUATPath();
    if (!FPaths::FileExists(UatPath))
    {
        return mcp_common::MakeErrorReply(
            FString::Printf(TEXT("Unreal Automation Tool (UAT) not found at: %s"), *UatPath));
    }

    const FString ProjectPath = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());

    FString CommandLine = FString::Printf(
        TEXT("BuildCookRun -project=\"%s\" -noP4 -utf8output -platform=%s -clientconfig=%s ")
        TEXT("-cook -allmaps -build -stage -pak -archive -archivedirectory=\"%s\""),
        *ProjectPath, *Platform, *Configuration, *ArchiveDirectory);
    if (!ExtraArgs.IsEmpty())
    {
        CommandLine += TEXT(" ");
        CommandLine += ExtraArgs;
    }

    TSharedPtr<FPackageBuildJob> Job = MakeShared<FPackageBuildJob>();
    Job->Platform = Platform;
    Job->Configuration = Configuration;
    Job->CommandLine = CommandLine;
    Job->StartTime = FDateTime::UtcNow();
    Job->Process = MakeShared<FSerializedUATProcess>(CommandLine);

    TWeakPtr<FPackageBuildJob> WeakJob = Job;

    Job->Process->OnOutput().BindLambda([WeakJob](FString Output)
    {
        if (TSharedPtr<FPackageBuildJob> PinnedJob = WeakJob.Pin())
        {
            FScopeLock Lock(&PinnedJob->StateLock);
            AppendOutputTail(PinnedJob->OutputTail, Output);
        }
    });
    Job->Process->OnCompleted().BindLambda([WeakJob](int32 ReturnCode)
    {
        if (TSharedPtr<FPackageBuildJob> PinnedJob = WeakJob.Pin())
        {
            FScopeLock Lock(&PinnedJob->StateLock);
            PinnedJob->bFinished = true;
            PinnedJob->ExitCode = ReturnCode;
            PinnedJob->EndTime = FDateTime::UtcNow();
        }
    });
    Job->Process->OnCanceled().BindLambda([WeakJob]()
    {
        if (TSharedPtr<FPackageBuildJob> PinnedJob = WeakJob.Pin())
        {
            FScopeLock Lock(&PinnedJob->StateLock);
            PinnedJob->bFinished = true;
            PinnedJob->bCanceled = true;
            PinnedJob->EndTime = FDateTime::UtcNow();
        }
    });
    Job->Process->OnLaunchFailed().BindLambda([WeakJob]()
    {
        if (TSharedPtr<FPackageBuildJob> PinnedJob = WeakJob.Pin())
        {
            FScopeLock Lock(&PinnedJob->StateLock);
            PinnedJob->bFinished = true;
            PinnedJob->bLaunchFailed = true;
            PinnedJob->EndTime = FDateTime::UtcNow();
        }
    });

    CurrentJob = Job;

    // FSerializedUATProcess::Launch() queues behind any other in-flight UAT process engine-wide; a launch that fails
    // now returns false or fires OnLaunchFailed, one queued fails later the same way. Either is read back here; a
    // refusal that fired nothing is recorded on the job, or it would read as running forever.
    const bool bLaunched = Job->Process->Launch();
    bool bLaunchFailed = false;
    {
        FScopeLock Lock(&Job->StateLock);
        if (!bLaunched && !Job->bFinished)
        {
            Job->bFinished = true;
            Job->bLaunchFailed = true;
            Job->EndTime = FDateTime::UtcNow();
        }
        bLaunchFailed = Job->bLaunchFailed;
    }
    const bool bStarted = !bLaunchFailed;

    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    Data->SetBoolField(TEXT("build_started"), bStarted);
    Data->SetBoolField(TEXT("already_running"), false);
    Data->SetStringField(TEXT("platform"), Platform);
    Data->SetStringField(TEXT("configuration"), Configuration);
    Data->SetStringField(TEXT("archive_directory"), ArchiveDirectory);
    Data->SetStringField(TEXT("command_line"), CommandLine);
    Data->SetStringField(TEXT("note"), bStarted
        ? TEXT("Build started asynchronously via UAT BuildCookRun. Poll get_package_build_status for progress/outcome.")
        : TEXT("UAT could not be launched; get_package_build_status reports launch_failed."));
    return mcp_common::MakeVerifiedReply(Data, bStarted,
        bStarted ? mcp_common::EMcpVerification::NotVerifiable : mcp_common::EMcpVerification::Failed,
        TEXT("FSerializedUATProcess::Launch return + the job's OnLaunchFailed flag"),
        TEXT("The launch is measured; the build runs asynchronously and its outcome is not -- poll get_package_build_status."),
        bStarted ? FString() : FString::Printf(TEXT("start_package_build: UAT could not be launched (%s)"), *UatPath));
}

// ---------------------------------------------------------------------------
// get_package_build_status
// ---------------------------------------------------------------------------
// MCP:get_package_build_status - Polls the state of the most recent start_package_build job: running / finished / canceled / launch-failed, with elapsed time and a tail of captured UAT output. Honest has_build:false if no build was ever started this editor session.
//   @returns { has_build: bool, running?: bool, finished?: bool, canceled?: bool, launch_failed?: bool, exit_code?: int, success?: bool, platform?: string, configuration?: string, elapsed_seconds?: number, output_tail?: string }
TSharedPtr<FJsonObject> HandleGetPackageBuildStatus(const TSharedPtr<FJsonObject>& Params)
{
    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    if (!CurrentJob.IsValid())
    {
        Data->SetBoolField(TEXT("has_build"), false);
        return mcp_common::MakeOkReply(Data);
    }

    FScopeLock Lock(&CurrentJob->StateLock);
    const FDateTime Now = FDateTime::UtcNow();
    const FDateTime EndPoint = CurrentJob->bFinished ? CurrentJob->EndTime : Now;
    const double ElapsedSeconds = (EndPoint - CurrentJob->StartTime).GetTotalSeconds();

    Data->SetBoolField(TEXT("has_build"), true);
    Data->SetBoolField(TEXT("running"), !CurrentJob->bFinished);
    Data->SetBoolField(TEXT("finished"), CurrentJob->bFinished);
    Data->SetBoolField(TEXT("canceled"), CurrentJob->bCanceled);
    Data->SetBoolField(TEXT("launch_failed"), CurrentJob->bLaunchFailed);
    Data->SetStringField(TEXT("platform"), CurrentJob->Platform);
    Data->SetStringField(TEXT("configuration"), CurrentJob->Configuration);
    Data->SetNumberField(TEXT("elapsed_seconds"), ElapsedSeconds);
    Data->SetStringField(TEXT("output_tail"), CurrentJob->OutputTail);
    if (CurrentJob->bFinished)
    {
        Data->SetNumberField(TEXT("exit_code"), CurrentJob->ExitCode);
        Data->SetBoolField(TEXT("success"),
            !CurrentJob->bCanceled && !CurrentJob->bLaunchFailed && CurrentJob->ExitCode == 0);
    }
    return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// cancel_package_build
// ---------------------------------------------------------------------------
// MCP:cancel_package_build - Stop the package build that start_package_build launched in this editor session, if it is still running: the whole process tree is killed (UAT and the UnrealBuildTool and cooker processes it spawned), so its partial output stays as it is and the build has to be started again from the beginning. A build launched outside this editor session is not seen. Idempotent: with no build running, or none started this session, nothing happens and canceled and was_running are false. canceled true means the kill was requested on a running build; cancel_confirmed is the job's own canceled flag read right after, usually still false because the processes end asynchronously. A build that ends on its own before the kill takes effect is an error with canceled false. Confirm with get_package_build_status (canceled true, running false) before starting a new build with start_package_build.
//   @returns { canceled: bool, was_running: bool, cancel_confirmed?: bool }
TSharedPtr<FJsonObject> HandleCancelPackageBuild(const TSharedPtr<FJsonObject>& Params)
{
    TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
    if (!CurrentJob.IsValid())
    {
        Data->SetBoolField(TEXT("canceled"), false);
        Data->SetBoolField(TEXT("was_running"), false);
        return mcp_common::MakeOkReply(Data);
    }

    bool bWasRunning = false;
    {
        FScopeLock Lock(&CurrentJob->StateLock);
        bWasRunning = !CurrentJob->bFinished;
    }

    Data->SetBoolField(TEXT("was_running"), bWasRunning);
    if (!bWasRunning)
    {
        // The job read above has already finished: nothing to cancel.
        Data->SetBoolField(TEXT("canceled"), false);
        return mcp_common::MakeOkReply(Data);
    }

    // Cancel only asks the process's worker thread to kill the tree; OnCanceled sets the job's flag once it has. The
    // job is read again: canceled already, still running (the kill is pending), or finished on its own meanwhile.
    CurrentJob->Process->Cancel(true);
    bool bCancelConfirmed = false;
    bool bEndedOnItsOwn = false;
    {
        FScopeLock Lock(&CurrentJob->StateLock);
        bCancelConfirmed = CurrentJob->bCanceled;
        bEndedOnItsOwn = CurrentJob->bFinished && !CurrentJob->bCanceled;
    }
    const bool bCancelStands = !bEndedOnItsOwn;
    Data->SetBoolField(TEXT("canceled"), bCancelStands);
    Data->SetBoolField(TEXT("cancel_confirmed"), bCancelConfirmed);
    mcp_common::EMcpVerification Verification = mcp_common::EMcpVerification::NotVerifiable;
    if (bCancelConfirmed)
    {
        Verification = mcp_common::EMcpVerification::Verified;
    }
    else if (bEndedOnItsOwn)
    {
        Verification = mcp_common::EMcpVerification::Failed;
    }
    return mcp_common::MakeVerifiedReply(Data, bCancelStands, Verification,
        TEXT("FMonitoredProcess::Cancel(kill tree) + the job's OnCanceled/OnCompleted flags"),
        bCancelConfirmed
            ? TEXT("The job already reports canceled.")
            : TEXT("The kill was requested on a running build; the processes end asynchronously -- poll get_package_build_status for canceled true, running false."),
        bCancelStands ? FString() : FString(
            TEXT("cancel_package_build: the build ended on its own before the kill took effect; read its outcome with get_package_build_status")));
}

const McpCommandFamilies::FRegistrar Registration =
{
    { TEXT("cancel_package_build"), &HandleCancelPackageBuild },
    { TEXT("get_package_build_status"), &HandleGetPackageBuildStatus },
    { TEXT("start_package_build"), &HandleStartPackageBuild },
};
} // namespace UEAgentPackagingCommands
