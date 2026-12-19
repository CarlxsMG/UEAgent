// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"
#include "Misc/EngineVersionComparison.h" // UE_VERSION_OLDER_THAN: the UE 5.7 paths

#include "AssetRegistry/AssetRegistryModule.h"
#include "AudioModulationStatics.h"
#include "Engine/World.h"
#include "Editor.h"
#include "Generators/SoundModulationLFO.h"
#include "IAudioModulation.h"                 // USoundModulatorBase
#include "Misc/PackageName.h"
#include "ScopedTransaction.h"                 // FScopedTransaction (UnrealEd): undo for set_control_bus_mix_stage_value
#include "Generators/SoundModulationADEnvelope.h"
#include "Generators/SoundModulationEnvelopeFollower.h"
#include "Sound/AudioBus.h"
#include "SoundControlBus.h"
#include "SoundControlBusMix.h"
#include "SoundModulationGenerator.h"
#include "SoundModulationParameter.h"
#include "SoundModulationPatch.h"
#include "SoundModulationValue.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

/**
 * Audio Modulation commands.
 *
 * Wraps the engine's runtime audio modulation plugin so an LLM can author control buses and attach them
 * to a bus mix (with its mix stages), author modulation patches (input buses + output parameter + bypass),
 * modulation parameters and generators (LFO, ADEnvelope, EnvelopeFollower), and push bus values at
 * runtime via UAudioModulationStatics.
 *
 * All commands are headless-safe: asset create/load, mix-stage editing, patch input/output authoring,
 * value push via the editor world. No PIE, no audio device required.
 */
namespace UEAgentAudioModulationCommands
{

// MCP-DOMAIN: Audio

namespace
{
	TSharedPtr<FJsonObject> AudioMod_CannotLoadReply(const TCHAR* What, const FString& Path)
	{
		return mcp_common::MakeErrorReply(FString::Printf(TEXT("Cannot load %s: %s"), What, *Path));
	}

	/** Calls Modify() and MarkPackageDirty() on the asset, then saves its package; true when the save succeeds. */
	bool AudioMod_ModifyDirtyAndSave(UObject* Asset)
	{
		Asset->Modify();
		Asset->MarkPackageDirty();
		return mcp_common::SaveAssetPackage(Asset->GetPackage(), Asset);
	}

	/** A new T of ConcreteClass at AssetPath (the PathParam param), registered and marked dirty; null, with
	 *  OutError set to the reply, when the path does not split or the package or object cannot be created. */
	template <typename T>
	T* AudioMod_NewAssetOfClass(const FString& AssetPath, UClass* ConcreteClass, const TCHAR* PathParam,
		const TCHAR* TypeName, TSharedPtr<FJsonObject>& OutError)
	{
		const FString PackagePathStr = FPackageName::GetLongPackagePath(AssetPath);
		const FString AssetName = FPackageName::GetShortName(AssetPath);
		if (PackagePathStr.IsEmpty() || AssetName.IsEmpty())
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Invalid %s '%s' (could not split into package/name)"), PathParam, *AssetPath));
			return nullptr;
		}

		const FString CreateFailed = FString::Printf(TEXT("Failed to create %s of class %s at %s"),
			TypeName, *ConcreteClass->GetName(), *AssetPath);
		FString CreateError;
		T* Asset = static_cast<T*>(mcp_common::NewAssetInPackage(ConcreteClass, AssetPath, AssetName, *CreateFailed, CreateError));
		if (!Asset)
		{
			OutError = mcp_common::MakeErrorReply(CreateError);
			return nullptr;
		}
		FAssetRegistryModule::AssetCreated(Asset);
		Asset->MarkPackageDirty();
		return Asset;
	}

	/** The reply of a create command that names its asset under PathKey, NameKey and ClassKey, then says whether
	 *  this call made it ("created") or found it there ("already_existed"). */
	TSharedPtr<FJsonObject> AudioMod_CreatedAssetData(const UObject* Asset, const TCHAR* PathKey, const TCHAR* NameKey,
		const TCHAR* ClassKey, const bool bCreated)
	{
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		Data->SetStringField(PathKey, Asset->GetPathName());
		Data->SetStringField(NameKey, Asset->GetName());
		Data->SetStringField(ClassKey, Asset->GetClass()->GetName());
		Data->SetBoolField(TEXT("created"), bCreated);
		Data->SetBoolField(TEXT("already_existed"), !bCreated);
		return Data;
	}

	/** The parameter's Settings: value_normalized, clamp_to_normalized_range and value_unit (0 without editor data). */
	void AudioMod_AddParameterSettings(const TSharedPtr<FJsonObject>& Data, const USoundModulationParameter* Param)
	{
		Data->SetNumberField(TEXT("value_normalized"), Param->Settings.ValueNormalized);
#if UE_VERSION_OLDER_THAN(5, 8, 0)
		// UE 5.7's FSoundModulationParameterSettings has no bClampToNormalizedRange (added in 5.8): the field is left out.
#else
		Data->SetBoolField(TEXT("clamp_to_normalized_range"), Param->Settings.bClampToNormalizedRange);
#endif
		Data->SetNumberField(TEXT("value_unit"), Param->Settings.ValueUnit);
	}

	/** The typed settings of an LFO, AD envelope or envelope follower generator, empty for another class.
	 *  bWithShape puts the LFO shape first. */
	TSharedPtr<FJsonObject> AudioMod_GeneratorSettingsJson(const USoundModulationGenerator* Gen, bool bWithShape)
	{
		TSharedPtr<FJsonObject> SettingsObj = MakeShared<FJsonObject>();
		if (const USoundModulationGeneratorLFO* LFO = Cast<USoundModulationGeneratorLFO>(Gen))
		{
			if (bWithShape)
			{
				SettingsObj->SetStringField(TEXT("shape"), UEnum::GetValueAsString(LFO->Params.Shape));
			}
			SettingsObj->SetNumberField(TEXT("frequency"), LFO->Params.Frequency);
			SettingsObj->SetNumberField(TEXT("amplitude"), LFO->Params.Amplitude);
			SettingsObj->SetNumberField(TEXT("offset"),    LFO->Params.Offset);
			SettingsObj->SetNumberField(TEXT("phase"),     LFO->Params.Phase);
		}
		else if (const USoundModulationGeneratorADEnvelope* AD = Cast<USoundModulationGeneratorADEnvelope>(Gen))
		{
			SettingsObj->SetNumberField(TEXT("attack_time"), AD->Params.AttackTime);
			SettingsObj->SetNumberField(TEXT("decay_time"),  AD->Params.DecayTime);
		}
		else if (const USoundModulationGeneratorEnvelopeFollower* EF = Cast<USoundModulationGeneratorEnvelopeFollower>(Gen))
		{
			SettingsObj->SetNumberField(TEXT("attack_time"),  EF->Params.AttackTime);
			SettingsObj->SetNumberField(TEXT("release_time"), EF->Params.ReleaseTime);
			SettingsObj->SetNumberField(TEXT("gain"),         EF->Params.Gain);
			SettingsObj->SetStringField(TEXT("audio_bus_path"),
				EF->Params.AudioBus ? EF->Params.AudioBus->GetPathName() : FString());
		}
		return SettingsObj;
	}

	/** Maps a case-insensitive LFO waveform name (Sine, UpSaw, DownSaw, Square, Triangle, Exponential, Random or
	 *  RandomSampleHold) to its shape; false for any other name. */
	bool AudioMod_ParseLFOShape(const FString& Waveform, ESoundModulationLFOShape& OutShape)
	{
		const FString Wf = Waveform.ToLower();
		if      (Wf == TEXT("sine"))        { OutShape = ESoundModulationLFOShape::Sine; }
		else if (Wf == TEXT("upsaw"))       { OutShape = ESoundModulationLFOShape::UpSaw; }
		else if (Wf == TEXT("downsaw"))     { OutShape = ESoundModulationLFOShape::DownSaw; }
		else if (Wf == TEXT("square"))      { OutShape = ESoundModulationLFOShape::Square; }
		else if (Wf == TEXT("triangle"))    { OutShape = ESoundModulationLFOShape::Triangle; }
		else if (Wf == TEXT("exponential")) { OutShape = ESoundModulationLFOShape::Exponential; }
		else if (Wf == TEXT("random") || Wf == TEXT("randomsamplehold") || Wf == TEXT("random_sample_hold"))
		{ OutShape = ESoundModulationLFOShape::RandomSampleHold; }
		else { return false; }
		return true;
	}

	/** Writes the LFO numbers present in Params (frequency, amplitude, offset, phase) onto the LFO; true when any was. */
	bool AudioMod_WriteLFONumbers(const TSharedPtr<FJsonObject>& Params, USoundModulationGeneratorLFO* LFO)
	{
		bool bAny = false;
		double Value = 0.0;
		if (Params->TryGetNumberField(TEXT("frequency"), Value)) { LFO->Params.Frequency = (float)Value; bAny = true; }
		if (Params->TryGetNumberField(TEXT("amplitude"), Value)) { LFO->Params.Amplitude = (float)Value; bAny = true; }
		if (Params->TryGetNumberField(TEXT("offset"),    Value)) { LFO->Params.Offset    = (float)Value; bAny = true; }
		if (Params->TryGetNumberField(TEXT("phase"),     Value)) { LFO->Params.Phase     = (float)Value; bAny = true; }
		return bAny;
	}

	/** The keys of Stored (settings read back from the asset, named as the request names them) whose number or bool
	 *  Params also gives but that read back different from it; numbers compare as the float the asset stores. */
	TArray<FString> AudioMod_MismatchedSettings(const TSharedPtr<FJsonObject>& Params, const TSharedPtr<FJsonObject>& Stored)
	{
		TArray<FString> Mismatched;
		for (const TPair<FString, TSharedPtr<FJsonValue>>& Field : Stored->Values)
		{
			double RequestedNumber = 0.0;
			bool bRequestedBool = false;
			if (Field.Value->Type == EJson::Number && Params->TryGetNumberField(Field.Key, RequestedNumber))
			{
				if (!FMath::IsNearlyEqual(Field.Value->AsNumber(), static_cast<double>(static_cast<float>(RequestedNumber)), 1.e-4))
				{
					Mismatched.Add(Field.Key);
				}
			}
			else if (Field.Value->Type == EJson::Boolean && Params->TryGetBoolField(Field.Key, bRequestedBool)
				&& Field.Value->AsBool() != bRequestedBool)
			{
				Mismatched.Add(Field.Key);
			}
		}
		return Mismatched;
	}

	/** The reply of an asset edit checked by reading it back: Data[Measured] = bApplied, and success needs both it
	 *  and the save, which ran either way, so the payload reports the state the asset was left in. */
	TSharedPtr<FJsonObject> AudioMod_CheckedSavedReply(const TSharedPtr<FJsonObject>& Data, bool bApplied,
		const TCHAR* Measured, bool bSaved, const TCHAR* Command)
	{
		Data->SetBoolField(Measured, bApplied);
		if (!bApplied)
		{
			Data->SetBoolField(TEXT("saved"), bSaved);
			return mcp_common::MakeOutcomeReply(Data, false, mcp_common::MeasuredOutcomeError(Command, Measured));
		}
		return mcp_common::MakeSavedReply(Data, bSaved, Command);
	}
}

// ---------------------------------------------------------------------------
// create_control_bus
// ---------------------------------------------------------------------------
// MCP:create_control_bus - Creates a USoundControlBus asset at package_path/bus_name, or loads the one already there, and saves it. initial_value is only echoed back as value, never written to the bus; push a runtime value with set_control_bus_value. Returns bus_path, default_value, created, already_existed, saved.
//   @param bus_name - Name of the control bus (e.g. "Bus_Volume")
//   @param package_path - Target content package path where the asset is created (default /Game/MCP)
//   @param initial_value - Number echoed back as value in the reply; it is not stored on the bus (default 1.0)
//   @returns { bus_path, bus_name, value, default_value, created, already_existed, saved }
TSharedPtr<FJsonObject> HandleCreateControlBus(
	const TSharedPtr<FJsonObject>& Params)
{
	FString BusName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_name"), BusName)) { return Missing; }
	FString PackagePath = mcp_common::DefaultAssetFolder();
	Params->TryGetStringField(TEXT("package_path"), PackagePath);
	double InitialValueD = 1.0;
	Params->TryGetNumberField(TEXT("initial_value"), InitialValueD);

	const FString FullPath = PackagePath / BusName;
	FString CreateError;
	bool bCreated = false;
	USoundControlBus* Bus = mcp_common::CreateOrLoadAsset<USoundControlBus>(FullPath, CreateError, &bCreated);
	if (!Bus)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Failed to create or load control bus: %s"), *CreateError));
	}
	const bool bAlreadyExisted = !bCreated;

	// Always save so the asset is durable.
	const bool bSaved = mcp_common::SaveAssetPackage(Bus->GetPackage(), Bus);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetStringField(TEXT("bus_name"), Bus->GetName());
	Data->SetNumberField(TEXT("value"), InitialValueD);
	Data->SetNumberField(TEXT("default_value"), Bus->GetDefaultNormalizedValue());
	Data->SetBoolField(TEXT("created"), bCreated);
	Data->SetBoolField(TEXT("already_existed"), bAlreadyExisted);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("create_control_bus"));
}

// ---------------------------------------------------------------------------
// create_control_bus_mix
// ---------------------------------------------------------------------------
// MCP:create_control_bus_mix - Creates a USoundControlBusMix asset at package_path/mix_name, or loads the one already there, and saves it. A new mix has no stages; add buses with add_bus_to_mix. Returns mix_path, mix_name, bus_count (its stage count), created, saved.
//   @param mix_name - Name of the control bus mix asset
//   @param package_path - Target content package path where the asset is created (default /Game/MCP)
//   @returns { mix_path, mix_name, bus_count, created, saved }
TSharedPtr<FJsonObject> HandleCreateControlBusMix(
	const TSharedPtr<FJsonObject>& Params)
{
	FString MixName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("mix_name"), MixName)) { return Missing; }
	FString PackagePath = mcp_common::DefaultAssetFolder();
	Params->TryGetStringField(TEXT("package_path"), PackagePath);

	const FString FullPath = PackagePath / MixName;
	FString CreateError;
	bool bCreated = false;
	USoundControlBusMix* Mix = mcp_common::CreateOrLoadAsset<USoundControlBusMix>(FullPath, CreateError, &bCreated);
	if (!Mix)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Failed to create or load control bus mix: %s"), *CreateError));
	}

	const bool bSaved = mcp_common::SaveAssetPackage(Mix->GetPackage(), Mix);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("mix_path"), Mix->GetPathName());
	Data->SetStringField(TEXT("mix_name"), Mix->GetName());
	Data->SetNumberField(TEXT("bus_count"), Mix->MixStages.Num());
	Data->SetBoolField(TEXT("created"), bCreated);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("create_control_bus_mix"));
}

// ---------------------------------------------------------------------------
// set_control_bus_value  (push a value into the bus at runtime via statics)
// ---------------------------------------------------------------------------
// MCP:set_control_bus_value - Pushes a runtime value into a USoundControlBus through a global bus mix of the editor world (UAudioModulationStatics::SetGlobalBusMixValue), fading over fade_time. Transient: the asset is not modified or saved. An editor world with no audio modulation manager (no audio device) is an error and nothing is pushed. The value is not read back, since the audio render thread applies it after the fade: verification says not_verifiable; read the live value with get_control_bus_info.
//   @param bus_path - Asset path to the USoundControlBus
//   @param value - New runtime bus value to push (required float)
//   @param fade_time - Fade time in seconds; a negative value reuses the last fade time of the global stage, or 0.1 s if none was set (default -1.0)
//   @returns { bus_path, value, fade_time, verification: { status: "not_verifiable", ... }, verification_checks }
TSharedPtr<FJsonObject> HandleSetControlBusValue(
	const TSharedPtr<FJsonObject>& Params)
{
	FString BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }
	double ValueD = 0.0;
	if (!Params->TryGetNumberField(TEXT("value"), ValueD))
	{
		return mcp_common::MakeErrorReply(TEXT("value (float) is required"));
	}
	double FadeTimeD = -1.0;
	Params->TryGetNumberField(TEXT("fade_time"), FadeTimeD);

	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("bus"), BusPath);
	}
	UWorld* World = nullptr;
	if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(World, TEXT("No editor world available; cannot push value"))) { return NoWorld; }

	// UAudioModulationStatics::SetGlobalBusMixValue is the canonical path
	// (UFUNCTION BlueprintCallable, AUDIOMODULATION_API). FadeTime<0 means
	// use the mix's default.
	// Without a modulation manager in the editor world (no audio device) the push goes nowhere.
	if (!UAudioModulationStatics::GetModulation(World))
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("The editor world has no audio modulation manager (no audio device), so no value can be pushed to %s; nothing changed"),
			*Bus->GetPathName()));
	}
	UAudioModulationStatics::SetGlobalBusMixValue(World, Bus, (float)ValueD, (float)FadeTimeD);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetNumberField(TEXT("value"), ValueD);
	Data->SetNumberField(TEXT("fade_time"), FadeTimeD);
	// The manager applies the mix on the audio render thread and fades to the value over fade_time, so nothing on
	// this thread holds the new value when the call returns.
	return mcp_common::MakeVerifiedReply(Data, true, mcp_common::EMcpVerification::NotVerifiable,
		TEXT("UAudioModulationStatics::SetGlobalBusMixValue"),
		TEXT("the bus value is applied on the audio render thread after fade_time; read it with get_control_bus_info"));
}

// ---------------------------------------------------------------------------
// add_bus_to_mix
// ---------------------------------------------------------------------------
// MCP:add_bus_to_mix - Adds a USoundControlBus to a USoundControlBusMix asset as a new stage whose target value is default_value, and saves the mix. A bus already in the mix is left unchanged (added false, already_in_mix true, not saved); edit a stage with set_control_bus_mix_stage_value. Returns mix_path, bus_path, bus_count, added, saved; for a new stage added is read back (one more stage, holding the bus), and false or a failed save makes success false.
//   @param mix_path - Asset path to the USoundControlBusMix
//   @param bus_path - Asset path to the USoundControlBus
//   @param default_value - Target value for the new mix stage (default 1.0)
//   @returns { mix_path, bus_path, bus_count, added, already_in_mix, saved, default_value }
TSharedPtr<FJsonObject> HandleAddBusToMix(
	const TSharedPtr<FJsonObject>& Params)
{
	FString MixPath, BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("mix_path"), MixPath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }
	double DefaultValueD = 1.0;
	Params->TryGetNumberField(TEXT("default_value"), DefaultValueD);

	USoundControlBusMix* Mix = LoadObject<USoundControlBusMix>(nullptr, *MixPath);
	if (!Mix)
	{
		return AudioMod_CannotLoadReply(TEXT("mix"), MixPath);
	}
	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("bus"), BusPath);
	}

	// Idempotency: a bus already in the mix is the state asked for, so nothing is added (added false) or saved.
	for (const FSoundControlBusMixStage& Stage : Mix->MixStages)
	{
		if (Stage.Bus == Bus)
		{
			TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
			Data->SetStringField(TEXT("mix_path"), Mix->GetPathName());
			Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
			Data->SetNumberField(TEXT("bus_count"), Mix->MixStages.Num());
			Data->SetBoolField(TEXT("added"), false);
			Data->SetBoolField(TEXT("already_in_mix"), true);
			Data->SetBoolField(TEXT("saved"), false);
			return mcp_common::MakeNoChangeReply(Data, TEXT("USoundControlBusMix::MixStages holds a stage with the bus"));
		}
	}

	// FSoundControlBusMixStage ctor seeds TargetValue; the inner
	// FSoundModulationMixValue (AttackTime/ReleaseTime) defaults are fine.
	FSoundControlBusMixStage NewStage(Bus, (float)DefaultValueD);
	const int32 StagesBefore = Mix->MixStages.Num();
	Mix->MixStages.Add(NewStage);
	const bool bSaved = mcp_common::SaveAssetPackage(Mix->GetPackage(), Mix);

	// Read back: one more stage, and the appended one holds the bus.
	const bool bAdded = Mix->MixStages.Num() == StagesBefore + 1 && Mix->MixStages.Last().Bus == Bus;
	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("mix_path"), Mix->GetPathName());
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetNumberField(TEXT("default_value"), DefaultValueD);
	Data->SetNumberField(TEXT("bus_count"), Mix->MixStages.Num());
	Data->SetBoolField(TEXT("already_in_mix"), false);
	return AudioMod_CheckedSavedReply(Data, bAdded, TEXT("added"), bSaved, TEXT("add_bus_to_mix"));
}

// ---------------------------------------------------------------------------
// get_control_bus_info
// ---------------------------------------------------------------------------
// MCP:get_control_bus_info - Read a USoundControlBus asset and its live value in the editor world without changing anything. default_value is the bus default normalized value; current_value is what UAudioModulationStatics::GetModulatorValue returns for the bus in the editor world, and the engine answers 1.0 for a bus that is not active there, so 1.0 alone does not prove a mix is applied; with no editor world it equals default_value. subsystem_active says whether the editor world has an audio modulation manager. A bus that cannot be loaded is an error. Push a value with set_control_bus_value; mix stages: get_control_bus_mix_info; patches: get_sound_modulation_patch_info; parameters and generators: get_modulation_parameter_info, get_modulation_generator_info.
//   @param bus_path - Asset path to the USoundControlBus, e.g. "/Game/Audio/Bus_Music.Bus_Music"
//   @returns { bus_path, default_value, current_value, subsystem_active }
TSharedPtr<FJsonObject> HandleGetModulationInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	FString BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }

	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("bus"), BusPath);
	}

	UWorld* World = mcp_common::GetEditorWorld();
	const float DefaultValue = Bus->GetDefaultNormalizedValue();
	float CurrentValue = DefaultValue;
	bool bSubsystemActive = false;
	if (World)
	{
		// GetModulatorValue returns 1.0f if the modulator is not active; treat
		// that as inactive rather than reading back a meaningful value.
		CurrentValue = UAudioModulationStatics::GetModulatorValue(World, Bus);
		// bSubsystemActive heuristic: if a non-zero manager is reachable, the
		// modulation subsystem is initialised.
		AudioModulation::FAudioModulationManager* Mgr =
			UAudioModulationStatics::GetModulation(World);
		bSubsystemActive = (Mgr != nullptr);
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetNumberField(TEXT("default_value"), DefaultValue);
	Data->SetNumberField(TEXT("current_value"), CurrentValue);
	Data->SetBoolField(TEXT("subsystem_active"), bSubsystemActive);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// get_control_bus_mix_info
// ---------------------------------------------------------------------------
// MCP:get_control_bus_mix_info - Reads the stages of a USoundControlBusMix asset without changing it. Returns mix_path, stage_count and stages, one per stage with bus_path (empty when the bus reference is cleared), target_value, attack_time and release_time. Edit a stage with set_control_bus_mix_stage_value.
//   @param mix_path - Asset path to the USoundControlBusMix
//   @returns { mix_path, stage_count, stages: [{ bus_path, target_value, attack_time, release_time }] }
TSharedPtr<FJsonObject> HandleGetControlBusMixInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	FString MixPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("mix_path"), MixPath)) { return Missing; }

	USoundControlBusMix* Mix = LoadObject<USoundControlBusMix>(nullptr, *MixPath);
	if (!Mix)
	{
		return AudioMod_CannotLoadReply(TEXT("mix"), MixPath);
	}

	TArray<TSharedPtr<FJsonValue>> StagesJson;
	for (const FSoundControlBusMixStage& Stage : Mix->MixStages)
	{
		TSharedPtr<FJsonObject> StageObj = MakeShared<FJsonObject>();
		// Stage.Bus is a TObjectPtr that may be null (stale/cleared reference).
		StageObj->SetStringField(TEXT("bus_path"),
			Stage.Bus ? Stage.Bus->GetPathName() : FString());
		StageObj->SetNumberField(TEXT("target_value"), Stage.Value.TargetValue);
		StageObj->SetNumberField(TEXT("attack_time"), Stage.Value.AttackTime);
		StageObj->SetNumberField(TEXT("release_time"), Stage.Value.ReleaseTime);
		StagesJson.Add(MakeShared<FJsonValueObject>(StageObj));
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("mix_path"), Mix->GetPathName());
	Data->SetNumberField(TEXT("stage_count"), Mix->MixStages.Num());
	Data->SetArrayField(TEXT("stages"), StagesJson);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// set_control_bus_mix_stage_value
// ---------------------------------------------------------------------------
// MCP:set_control_bus_mix_stage_value - Sets the stored target value, and optionally the attack and release fade times in seconds, of the stage a USoundControlBus has in a USoundControlBusMix asset, then saves the mix; success requires the save and every given value read back from the stage (updated; mismatched_settings names any that differ). Only that bus's first stage is edited, inside an undo transaction; a bus that is not in the mix is an error (add it with add_bus_to_mix). It edits the asset, not a live value: push a runtime value with set_control_bus_value. Read the stages with get_control_bus_mix_info.
//   @param mix_path - Asset path to the USoundControlBusMix
//   @param bus_path - Asset path to the USoundControlBus whose stage is edited
//   @param target_value - New stage target value (required float)
//   @param attack_time - Optional attack interpolation time in seconds
//   @param release_time - Optional release interpolation time in seconds
//   @returns { mix_path, bus_path, target_value, attack_time, release_time, mismatched_settings, updated, saved }
TSharedPtr<FJsonObject> HandleSetControlBusMixStageValue(
	const TSharedPtr<FJsonObject>& Params)
{
	FString MixPath, BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("mix_path"), MixPath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }
	double TargetValueD = 0.0;
	if (!Params->TryGetNumberField(TEXT("target_value"), TargetValueD))
	{
		return mcp_common::MakeErrorReply(TEXT("target_value (float) is required"));
	}

	USoundControlBusMix* Mix = LoadObject<USoundControlBusMix>(nullptr, *MixPath);
	if (!Mix)
	{
		return AudioMod_CannotLoadReply(TEXT("mix"), MixPath);
	}
	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("bus"), BusPath);
	}

	// Optional fade overrides — only applied when the caller supplies them.
	double AttackTimeD = 0.0, ReleaseTimeD = 0.0;
	const bool bHasAttack = Params->TryGetNumberField(TEXT("attack_time"), AttackTimeD);
	const bool bHasRelease = Params->TryGetNumberField(TEXT("release_time"), ReleaseTimeD);

	// Find the stage owned by this bus. We do NOT auto-add: editing a value on a
	// bus that is not in the mix is an honest error, not a silent create.
	FSoundControlBusMixStage* TargetStage = nullptr;
	for (FSoundControlBusMixStage& Stage : Mix->MixStages)
	{
		if (Stage.Bus == Bus)
		{
			TargetStage = &Stage;
			break;
		}
	}
	if (!TargetStage)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Cannot find stage for bus: %s"), *Bus->GetPathName()));
	}

	// Recorded before the write so the edit can be undone.
	const FScopedTransaction Transaction(NSLOCTEXT("UEAgent", "SetControlBusMixStageValue", "Set Control Bus Mix Stage Value"));
	Mix->Modify();

	TargetStage->Value.TargetValue = (float)TargetValueD;
	if (bHasAttack)  { TargetStage->Value.AttackTime  = (float)AttackTimeD; }
	if (bHasRelease) { TargetStage->Value.ReleaseTime = (float)ReleaseTimeD; }

	const bool bSaved = mcp_common::SaveAssetPackage(Mix->GetPackage(), Mix);

	// Read back from the (persisted) stage so the report reflects stored state.
	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("mix_path"), Mix->GetPathName());
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetNumberField(TEXT("target_value"), TargetStage->Value.TargetValue);
	Data->SetNumberField(TEXT("attack_time"), TargetStage->Value.AttackTime);
	Data->SetNumberField(TEXT("release_time"), TargetStage->Value.ReleaseTime);
	// The verdict compares those stored values with the ones the request gave.
	const TArray<FString> Mismatched = AudioMod_MismatchedSettings(Params, Data);
	Data->SetArrayField(TEXT("mismatched_settings"), mcp_common::StringsToJson(Mismatched));
	return AudioMod_CheckedSavedReply(Data, Mismatched.IsEmpty(), TEXT("updated"), bSaved,
		TEXT("set_control_bus_mix_stage_value"));
}

// ---------------------------------------------------------------------------
// remove_bus_from_mix
// ---------------------------------------------------------------------------
// MCP:remove_bus_from_mix - Removes every stage that uses a USoundControlBus from a USoundControlBusMix asset and saves the mix; a removal succeeds only when the mix reaches disk. A bus that is not in the mix is already the state asked for: the call succeeds with removed false and already_absent true, and saves nothing. Returns mix_path, bus_path, removed, already_absent, stage_count, saved.
//   @param mix_path - Asset path to the USoundControlBusMix
//   @param bus_path - Asset path to the USoundControlBus to remove from the mix
//   @returns { mix_path, bus_path, removed, already_absent, stage_count, saved }
TSharedPtr<FJsonObject> HandleRemoveBusFromMix(
	const TSharedPtr<FJsonObject>& Params)
{
	FString MixPath, BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("mix_path"), MixPath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }

	USoundControlBusMix* Mix = LoadObject<USoundControlBusMix>(nullptr, *MixPath);
	if (!Mix)
	{
		return AudioMod_CannotLoadReply(TEXT("mix"), MixPath);
	}
	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("bus"), BusPath);
	}

	const int32 Removed = Mix->MixStages.RemoveAll(
		[&](const FSoundControlBusMixStage& Stage) { return Stage.Bus == Bus; });

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("mix_path"), Mix->GetPathName());
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetBoolField(TEXT("removed"), Removed > 0);
	Data->SetBoolField(TEXT("already_absent"), Removed == 0);
	Data->SetNumberField(TEXT("stage_count"), Mix->MixStages.Num());

	// Idempotency: a bus that was never in the mix is already the state asked for, so nothing
	// changed and nothing is saved.
	if (Removed == 0)
	{
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data, TEXT("USoundControlBusMix::MixStages holds no stage with the bus"));
	}
	const bool bSaved = mcp_common::SaveAssetPackage(Mix->GetPackage(), Mix);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("remove_bus_from_mix"));
}

// ---------------------------------------------------------------------------
// create_sound_modulation_patch
// ---------------------------------------------------------------------------
// MCP:create_sound_modulation_patch - Create an empty sound modulation patch asset at package_path/patch_name (no inputs, no output parameter, bypassed with bBypass true), then save it; there is no undo step. A patch combines control buses into the value of one output parameter; for a single bus use create_control_bus, for a time-varying source create_modulation_generator. Idempotent: a patch already at that path is returned untouched as it stands, nothing is saved and already_existed is true. An invalid path, or an asset of another type at it, is an error and nothing changes; a failed save (for example while PIE runs) makes success false with the asset only in memory. Then add buses with add_modulation_input_to_patch, set the output with set_modulation_patch_output_parameter (a parameter from create_modulation_parameter), turn bypass off with set_modulation_patch_bypass, and read it back with get_sound_modulation_patch_info.
//   @param patch_name - Asset name of the patch without its folder, e.g. "Patch_Volume"; appended to package_path.
//   @param package_path - Content folder for the asset, e.g. "/Game/Audio/Mod" (default /Game/MCP); created when missing.
//   @returns { patch_path, patch_name, bBypass, input_count, output_parameter_path, created, already_existed, saved }
TSharedPtr<FJsonObject> HandleCreateSoundModulationPatch(
	const TSharedPtr<FJsonObject>& Params)
{
	FString PatchName;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("patch_name"), PatchName)) { return Missing; }
	FString PackagePath = mcp_common::DefaultAssetFolder();
	Params->TryGetStringField(TEXT("package_path"), PackagePath);

	const FString FullPath = PackagePath / PatchName;
	if (TSharedPtr<FJsonObject> Invalid = mcp_common::InvalidPackageNameReply(FullPath)) { return Invalid; }

	// Both outcomes report the patch's settings as they stand.
	auto BuildPayload = [](const USoundModulationPatch* Patch, bool bCreated) -> TSharedPtr<FJsonObject>
	{
		TSharedPtr<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("patch_path"), Patch->GetPathName());
		Payload->SetStringField(TEXT("patch_name"), Patch->GetName());
		Payload->SetBoolField(TEXT("bBypass"), Patch->PatchSettings.bBypass);
		Payload->SetNumberField(TEXT("input_count"), Patch->PatchSettings.Inputs.Num());
		Payload->SetStringField(TEXT("output_parameter_path"),
			Patch->PatchSettings.OutputParameter
				? Patch->PatchSettings.OutputParameter->GetPathName() : FString());
		Payload->SetBoolField(TEXT("created"), bCreated);
		return Payload;
	};

	// Idempotency probe: load first. If it already exists we keep the existing
	// instance untouched (do NOT reset/rebuild — that would wipe inputs/output
	// the caller has already authored).
	if (USoundModulationPatch* Existing = LoadObject<USoundModulationPatch>(nullptr, *FullPath))
	{
		TSharedPtr<FJsonObject> Data = BuildPayload(Existing, /*bCreated=*/false);
		Data->SetBoolField(TEXT("already_existed"), true);
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data, TEXT("LoadObject<USoundModulationPatch> found a patch at the path"));
	}

	FString CreateError;
	bool bCreated = false;
	USoundModulationPatch* Patch = mcp_common::CreateOrLoadAsset<USoundModulationPatch>(FullPath, CreateError, &bCreated);
	if (!Patch)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Failed to create or load sound modulation patch: %s"), *CreateError));
	}

	const bool bSaved = mcp_common::SaveAssetPackage(Patch->GetPackage(), Patch);

	TSharedPtr<FJsonObject> Data = BuildPayload(Patch, bCreated);
	Data->SetBoolField(TEXT("already_existed"), false);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("create_sound_modulation_patch"));
}

// ---------------------------------------------------------------------------
// add_modulation_input_to_patch
// ---------------------------------------------------------------------------
// MCP:add_modulation_input_to_patch - Add a control bus as an input of a sound modulation patch asset, so the patch's output follows that bus, then save the patch. Use it after create_sound_modulation_patch and create_control_bus, which make the two assets; see the inputs with get_sound_modulation_patch_info, take one out with remove_modulation_input_from_patch, and set what the patch drives with set_modulation_patch_output_parameter. Idempotent per bus: a bus whose asset name is already an input is not added again (added false, already_present true) and nothing is saved. A patch or bus path that does not load is an error and nothing changes. One undo step that removes the input again; added is read back (one more input, holding the bus), and false or a failed save answers success false with the change kept in memory.
//   @hints additive idempotent
//   @param patch_path - Asset path of the sound modulation patch, e.g. "/Game/Audio/Mod/SMP_Ducking", as create_sound_modulation_patch returns it.
//   @param bus_path - Asset path of the control bus to add, e.g. "/Game/Audio/Mod/CB_Music", as create_control_bus returns it.
//   @param input_name - Ignored: the engine input struct has no name field, so the value is only written to the log (default empty)
//   @returns { patch_path, bus_path, input_count, added, already_present, saved }
TSharedPtr<FJsonObject> HandleAddModulationInputToPatch(
	const TSharedPtr<FJsonObject>& Params)
{
	FString PatchPath, BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("patch_path"), PatchPath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }
	FString InputName;
	Params->TryGetStringField(TEXT("input_name"), InputName);

	USoundModulationPatch* Patch = LoadObject<USoundModulationPatch>(nullptr, *PatchPath);
	if (!Patch)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation patch"), PatchPath);
	}
	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("control bus"), BusPath);
	}

	// Idempotency: dedup by the bus's FName (not by pointer — a re-loaded bus
	// is the same UObject on disk).
	const FName BusName = Bus->GetFName();
	for (const FSoundControlModulationInput& In : Patch->PatchSettings.Inputs)
	{
		if (In.Bus && In.Bus->GetFName() == BusName)
		{
			TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
			Data->SetStringField(TEXT("patch_path"), Patch->GetPathName());
			Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
			Data->SetNumberField(TEXT("input_count"), Patch->PatchSettings.Inputs.Num());
			Data->SetBoolField(TEXT("added"), false);
			Data->SetBoolField(TEXT("already_present"), true);
			Data->SetBoolField(TEXT("saved"), false);
			return mcp_common::MakeNoChangeReply(Data,
				TEXT("USoundModulationPatch PatchSettings.Inputs holds an input whose bus has that asset name"));
		}
	}

	FSoundControlModulationInput NewInput;
	NewInput.Bus = Bus;
	if (!InputName.IsEmpty())
	{
		// FSoundControlModulationInput exposes Bus as the canonical identity;
		// Name is not a UPROPERTY field on the struct (SoundModulationPatch.h),
		// so we just record it on the transient side via a log for traceability.
		UE_LOG(LogTemp, Verbose, TEXT("add_modulation_input_to_patch: input_name='%s' requested but not stored (FSoundControlModulationInput has no Name UPROPERTY)"),
			*InputName);
	}
	// Recorded (Modify) BEFORE the input is added, so undo removes it again.
	Patch->Modify();
	const int32 InputsBefore = Patch->PatchSettings.Inputs.Num();
	Patch->PatchSettings.Inputs.Add(NewInput);
	const bool bSaved = AudioMod_ModifyDirtyAndSave(Patch);

	// Read back: one more input, and the appended one holds the bus.
	const bool bAdded = Patch->PatchSettings.Inputs.Num() == InputsBefore + 1 && Patch->PatchSettings.Inputs.Last().Bus == Bus;
	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("patch_path"), Patch->GetPathName());
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetNumberField(TEXT("input_count"), Patch->PatchSettings.Inputs.Num());
	Data->SetBoolField(TEXT("already_present"), false);
	return AudioMod_CheckedSavedReply(Data, bAdded, TEXT("added"), bSaved, TEXT("add_modulation_input_to_patch"));
}

// ---------------------------------------------------------------------------
// remove_modulation_input_from_patch
// ---------------------------------------------------------------------------
// MCP:remove_modulation_input_from_patch - Remove every input of a USoundModulationPatch asset whose control bus has the same asset name as the bus at bus_path (so a same-named bus in another folder matches too), in one undo step (undo restores the inputs), then save the patch. Inverse of add_modulation_input_to_patch; list the inputs first with get_sound_modulation_patch_info. Idempotent: when no input matches, nothing is changed or saved and the call succeeds with removed false and already_removed true. A patch or bus that does not load is an error and nothing changes; a removal succeeds only when the patch reaches disk, so a failed save (for example while PIE runs) makes success false with the inputs gone only in memory. input_count is the number of inputs left.
//   @param patch_path - Asset path of the USoundModulationPatch, e.g. "/Game/Audio/Mod/MP_Volume", as create_sound_modulation_patch returns it.
//   @param bus_path - Asset path of an existing USoundControlBus, e.g. "/Game/Audio/Mod/CB_Music"; it must load, and only its asset name is compared with the inputs' buses.
//   @returns { patch_path, bus_path, removed, already_removed, input_count, saved }
TSharedPtr<FJsonObject> HandleRemoveModulationInputFromPatch(
	const TSharedPtr<FJsonObject>& Params)
{
	FString PatchPath, BusPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("patch_path"), PatchPath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("bus_path"), BusPath)) { return Missing; }

	USoundModulationPatch* Patch = LoadObject<USoundModulationPatch>(nullptr, *PatchPath);
	if (!Patch)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation patch"), PatchPath);
	}
	USoundControlBus* Bus = LoadObject<USoundControlBus>(nullptr, *BusPath);
	if (!Bus)
	{
		return AudioMod_CannotLoadReply(TEXT("control bus"), BusPath);
	}

	const FName BusName = Bus->GetFName();
	auto UsesBus = [&BusName](const FSoundControlModulationInput& In)
	{
		return In.Bus && In.Bus->GetFName() == BusName;
	};
	// The patch is recorded (Modify) BEFORE the inputs change, so undo restores them; with no match nothing is
	// recorded, changed or saved.
	int32 Removed = 0;
	if (Patch->PatchSettings.Inputs.ContainsByPredicate(UsesBus))
	{
		Patch->Modify();
		Removed = Patch->PatchSettings.Inputs.RemoveAll(UsesBus);
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("patch_path"), Patch->GetPathName());
	Data->SetStringField(TEXT("bus_path"), Bus->GetPathName());
	Data->SetBoolField(TEXT("removed"), Removed > 0);
	Data->SetBoolField(TEXT("already_removed"), Removed == 0);
	Data->SetNumberField(TEXT("input_count"), Patch->PatchSettings.Inputs.Num());

	// Idempotency: no input on that bus is already the state asked for, so nothing changed and
	// nothing is saved.
	if (Removed == 0)
	{
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data,
			TEXT("USoundModulationPatch PatchSettings.Inputs holds no input whose bus has that asset name"));
	}
	const bool bSaved = AudioMod_ModifyDirtyAndSave(Patch);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("remove_modulation_input_from_patch"));
}

// ---------------------------------------------------------------------------
// set_modulation_patch_bypass
// ---------------------------------------------------------------------------
// MCP:set_modulation_patch_bypass - Set the bBypass flag of a USoundModulationPatch asset, in one undo step (undo restores the old value), and save it. A bypassed patch stays active but outputs the default value of its output parameter, so a patch made by create_sound_modulation_patch (which starts bypassed) does nothing until this sets bypass false. Typical order: add_modulation_input_to_patch, set_modulation_patch_output_parameter, then this; read the result with get_sound_modulation_patch_info. It always writes and saves, even when the flag already had that value; bBypass is read back after the write, and updated (false makes success false) says it holds the requested value. A patch that does not load or a missing bypass is an error and nothing changes; a failed save (for example while PIE runs) makes success false with the change only in memory.
//   @param patch_path - Asset path of the USoundModulationPatch, e.g. "/Game/Audio/Mod/MP_Volume", as create_sound_modulation_patch returns it.
//   @param bypass - true bypasses the patch (it outputs its parameter's default); false makes it apply its inputs. Required.
//   @returns { patch_path, bBypass, updated, saved }
TSharedPtr<FJsonObject> HandleSetModulationPatchBypass(
	const TSharedPtr<FJsonObject>& Params)
{
	FString PatchPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("patch_path"), PatchPath)) { return Missing; }
	bool Bypass = false;
	if (!Params->TryGetBoolField(TEXT("bypass"), Bypass))
	{
		return mcp_common::MakeErrorReply(TEXT("bypass (bool) is required"));
	}

	USoundModulationPatch* Patch = LoadObject<USoundModulationPatch>(nullptr, *PatchPath);
	if (!Patch)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation patch"), PatchPath);
	}

	// Recorded (Modify) BEFORE the write, so undo restores the old flag.
	Patch->Modify();
	Patch->PatchSettings.bBypass = Bypass;
	const bool bSaved = AudioMod_ModifyDirtyAndSave(Patch);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("patch_path"), Patch->GetPathName());
	Data->SetBoolField(TEXT("bBypass"), Patch->PatchSettings.bBypass);
	return AudioMod_CheckedSavedReply(Data, Patch->PatchSettings.bBypass == Bypass, TEXT("updated"), bSaved,
		TEXT("set_modulation_patch_bypass"));
}

// ---------------------------------------------------------------------------
// set_modulation_patch_output_parameter
// ---------------------------------------------------------------------------
// MCP:set_modulation_patch_output_parameter - Sets the output USoundModulationParameter of a USoundModulationPatch asset, or clears it when parameter_path is an empty string, in one undo step (undo restores the previous one), and saves the patch. Returns patch_path, parameter_path and parameter_class as stored (empty after a clear), updated, cleared, saved; updated says the stored parameter is the one asked for, and false or a failed save makes success false. Create a parameter with create_modulation_parameter.
//   @param patch_path - Asset path to the USoundModulationPatch
//   @param parameter_path - Asset path to the USoundModulationParameter (or empty string to clear)
//   @returns { patch_path, parameter_path, parameter_class, updated, cleared, saved }
TSharedPtr<FJsonObject> HandleSetModulationPatchOutputParameter(
	const TSharedPtr<FJsonObject>& Params)
{
	FString PatchPath, ParameterPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("patch_path"), PatchPath)) { return Missing; }
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_path"), ParameterPath, mcp_common::EAllowEmpty::Yes)) { return Missing; }

	USoundModulationPatch* Patch = LoadObject<USoundModulationPatch>(nullptr, *PatchPath);
	if (!Patch)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation patch"), PatchPath);
	}

	// Empty path = clear the parameter assignment (honest path; not a fallback).
	const bool bCleared = ParameterPath.IsEmpty();
	USoundModulationParameter* Param = nullptr;
	if (!bCleared)
	{
		Param = LoadObject<USoundModulationParameter>(nullptr, *ParameterPath);
		if (!Param)
		{
			return AudioMod_CannotLoadReply(TEXT("sound modulation parameter"), ParameterPath);
		}
	}

	// Recorded (Modify) BEFORE the write, so undo restores the previous output parameter.
	Patch->Modify();
	Patch->PatchSettings.OutputParameter = Param;
	const bool bSaved = AudioMod_ModifyDirtyAndSave(Patch);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("patch_path"), Patch->GetPathName());
	Data->SetStringField(TEXT("parameter_path"),
		Patch->PatchSettings.OutputParameter
			? Patch->PatchSettings.OutputParameter->GetPathName() : FString());
	Data->SetStringField(TEXT("parameter_class"),
		Patch->PatchSettings.OutputParameter
			? Patch->PatchSettings.OutputParameter->GetClass()->GetName() : FString());
	Data->SetBoolField(TEXT("cleared"), bCleared);
	// Read back: the patch's output parameter is the one asked for (none after a clear).
	return AudioMod_CheckedSavedReply(Data, Patch->PatchSettings.OutputParameter == Param, TEXT("updated"), bSaved,
		TEXT("set_modulation_patch_output_parameter"));
}

// ---------------------------------------------------------------------------
// get_sound_modulation_patch_info
// ---------------------------------------------------------------------------
// MCP:get_sound_modulation_patch_info - Read a USoundModulationPatch asset without changing it: bBypass (a bypassed patch outputs the default value of its output parameter), output_parameter with its path and class (null when none is set), and one inputs entry per input, in order, holding the bus path (empty when that input has no bus) and a name that is always empty because the engine input struct has no name. A patch that cannot be loaded is an error. Change it with set_modulation_patch_bypass, set_modulation_patch_output_parameter, add_modulation_input_to_patch and remove_modulation_input_from_patch; make one with create_sound_modulation_patch; read an input bus with get_control_bus_info and the output parameter with get_modulation_parameter_info.
//   @param patch_path - Asset path to the USoundModulationPatch, e.g. "/Game/Audio/Patch_Duck.Patch_Duck"
//   @returns { patch_path, bBypass, output_parameter: { path, class } | null, inputs: [{ bus: { path }, name }], input_count }
TSharedPtr<FJsonObject> HandleGetSoundModulationPatchInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	FString PatchPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("patch_path"), PatchPath)) { return Missing; }

	USoundModulationPatch* Patch = LoadObject<USoundModulationPatch>(nullptr, *PatchPath);
	if (!Patch)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation patch"), PatchPath);
	}

	TArray<TSharedPtr<FJsonValue>> InputsJson;
	for (const FSoundControlModulationInput& In : Patch->PatchSettings.Inputs)
	{
		TSharedPtr<FJsonObject> BusObj = MakeShared<FJsonObject>();
		BusObj->SetStringField(TEXT("path"),
			In.Bus ? In.Bus->GetPathName() : FString());

		TSharedPtr<FJsonObject> InputObj = MakeShared<FJsonObject>();
		InputObj->SetObjectField(TEXT("bus"), BusObj);
		// FSoundControlModulationInput has no Name UPROPERTY (header :32-52),
		// so we emit empty string for stability.
		InputObj->SetStringField(TEXT("name"), FString());

		InputsJson.Add(MakeShared<FJsonValueObject>(InputObj));
	}

	TSharedPtr<FJsonObject> OutObj = MakeShared<FJsonObject>();
	if (Patch->PatchSettings.OutputParameter)
	{
		OutObj->SetStringField(TEXT("path"), Patch->PatchSettings.OutputParameter->GetPathName());
		OutObj->SetStringField(TEXT("class"), Patch->PatchSettings.OutputParameter->GetClass()->GetName());
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("patch_path"), Patch->GetPathName());
	Data->SetBoolField(TEXT("bBypass"), Patch->PatchSettings.bBypass);
	if (OutObj->Values.Num() > 0)
	{
		Data->SetObjectField(TEXT("output_parameter"), OutObj);
	}
	else
	{
		Data->SetField(TEXT("output_parameter"), MakeShared<FJsonValueNull>());
	}
	Data->SetArrayField(TEXT("inputs"), InputsJson);
	Data->SetNumberField(TEXT("input_count"), Patch->PatchSettings.Inputs.Num());
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// create_modulation_parameter
// ---------------------------------------------------------------------------
// MCP:create_modulation_parameter - Create a sound modulation parameter asset of one concrete class at parameter_path, with the engine's default settings, then save it; there is no undo step. A parameter is what a modulation patch outputs to (set_modulation_patch_output_parameter), and its class sets the unit and mixing (Volume in decibels, Frequency in hertz...). Idempotent: when a modulation parameter already exists at that path it is returned untouched with its real class, parameter_class is not checked, nothing is saved and already_existed is true. An unknown class, a path that does not split into folder and name, or an asset of another type there is an error and nothing changes; a failed save (for example while PIE runs) makes success false with the asset only in memory. Tune it with set_properties (its Settings struct) and read it with get_modulation_parameter_info.
//   @param parameter_path - Full asset path, folder plus asset name, e.g. "/Game/Audio/Mod/Param_Volume"; the last segment becomes the asset name and a missing folder is created.
//   @param parameter_class - Concrete class name (case-insensitive). One of: Volume, Frequency, LPFrequency, HPFrequency, Bipolar, Additive, Scaled; the engine spellings LPFFrequency and HPFFrequency are accepted too. Not checked when a parameter already exists at parameter_path.
//   @returns { parameter_path, parameter_name, parameter_class, created, already_existed, saved }
TSharedPtr<FJsonObject> HandleCreateModulationParameter(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ParameterPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_path"), ParameterPath)) { return Missing; }
	FString ParameterClass;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_class"), ParameterClass)) { return Missing; }

	// Idempotency probe: if the asset exists, return it untouched (do not
	// reset/rebuild — that would wipe Settings the caller has already
	// authored). We re-resolve the class from the existing object so the
	// reported parameter_class reflects ground truth, not the request string.
	if (USoundModulationParameter* Existing = LoadObject<USoundModulationParameter>(nullptr, *ParameterPath))
	{
		TSharedPtr<FJsonObject> Data = AudioMod_CreatedAssetData(
			Existing, TEXT("parameter_path"), TEXT("parameter_name"), TEXT("parameter_class"), /*bCreated=*/false);
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data, TEXT("LoadObject<USoundModulationParameter> found a parameter at the path"));
	}

	// Resolve the concrete class from the friendly name. USoundModulationParameter
	// is abstract (header :48 declares the base; the engine plugin does not
	// ship a factory for it — see AudioModulationClassTemplates.h, which only
	// covers generators). We therefore switch over the supported concrete
	// subclasses directly.
	const FString ClassLower = ParameterClass.ToLower();
	UClass* ConcreteClass = nullptr;
	if      (ClassLower == TEXT("volume"))         { ConcreteClass = USoundModulationParameterVolume::StaticClass(); }
	else if (ClassLower == TEXT("frequency"))      { ConcreteClass = USoundModulationParameterFrequency::StaticClass(); }
	// The engine classes are USoundModulationParameterLPFFrequency / HPFFrequency: both spellings resolve.
	else if (ClassLower == TEXT("lpfrequency") || ClassLower == TEXT("lpffrequency")) { ConcreteClass = USoundModulationParameterLPFFrequency::StaticClass(); }
	else if (ClassLower == TEXT("hpfrequency") || ClassLower == TEXT("hpffrequency")) { ConcreteClass = USoundModulationParameterHPFFrequency::StaticClass(); }
	else if (ClassLower == TEXT("bipolar"))        { ConcreteClass = USoundModulationParameterBipolar::StaticClass(); }
	else if (ClassLower == TEXT("additive"))       { ConcreteClass = USoundModulationParameterAdditive::StaticClass(); }
	else if (ClassLower == TEXT("scaled"))         { ConcreteClass = USoundModulationParameterScaled::StaticClass(); }
	if (!ConcreteClass)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Unknown parameter_class '%s'. Expected one of: Volume, Frequency, LPFrequency, HPFrequency, Bipolar, Additive, Scaled"),
				*ParameterClass));
	}

	TSharedPtr<FJsonObject> Error;
	USoundModulationParameter* Param = AudioMod_NewAssetOfClass<USoundModulationParameter>(
		ParameterPath, ConcreteClass, TEXT("parameter_path"), TEXT("USoundModulationParameter"), Error);
	if (!Param)
	{
		return Error;
	}

	const bool bSaved = mcp_common::SaveAssetPackage(Param->GetPackage(), Param);

	TSharedPtr<FJsonObject> Data = AudioMod_CreatedAssetData(
		Param, TEXT("parameter_path"), TEXT("parameter_name"), TEXT("parameter_class"), /*bCreated=*/true);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("create_modulation_parameter"));
}

// ---------------------------------------------------------------------------
// set_modulation_parameter_settings
// ---------------------------------------------------------------------------
// MCP:set_modulation_parameter_settings - Change the default value and range settings of a sound modulation parameter asset (the value a modulator starts from, and whether it is clamped to 0-1), then save it. Use it after create_modulation_parameter, which makes the asset; read the settings back with get_modulation_parameter_info. Only the fields you pass change; the others keep their value, and a call with none of them still saves the asset. A path that does not load as a modulation parameter is an error, and so is clamp_to_normalized_range on Unreal Engine 5.7, which lacks that setting; nothing changes then. Idempotent: the same values give the same asset. One undo step that restores the previous settings; every given field is read back (updated; mismatched_settings names any that differ), and a mismatch or a failed save answers success false with the change kept in memory.
//   @retired set_properties - object_path=<modulation parameter>, properties={"Settings":{"ValueNormalized":0.5}}, save=true
//   @param parameter_path - Asset path to the USoundModulationParameter
//   @param value_normalized - Default value in normalized units, from 0 to 1 (e.g. 0.5); written as given, without clamping.
//   @param clamp_to_normalized_range - true to keep the parameter's value within 0-1, false to let it go outside; Unreal Engine 5.8 only (refused on 5.7).
//   @param value_unit - Default value in the parameter's own unit (for example decibels or hertz), shown in the editor; editor-only.
//   @returns { parameter_path, value_normalized, clamp_to_normalized_range, value_unit, mismatched_settings, updated, saved }
TSharedPtr<FJsonObject> HandleSetModulationParameterSettings(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ParameterPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_path"), ParameterPath)) { return Missing; }

	USoundModulationParameter* Param = LoadObject<USoundModulationParameter>(nullptr, *ParameterPath);
	if (!Param)
	{
		return AudioMod_CannotLoadReply(TEXT("sound modulation parameter"), ParameterPath);
	}

#if UE_VERSION_OLDER_THAN(5, 8, 0)
	// UE 5.7's FSoundModulationParameterSettings has no bClampToNormalizedRange (added in 5.8): that one field is
	// refused before anything is written; the other settings work as on 5.8.
	bool bClampOn57 = false;
	if (Params->TryGetBoolField(TEXT("clamp_to_normalized_range"), bClampOn57))
	{
		return mcp_common::MakeErrorReply(TEXT("clamp_to_normalized_range needs Unreal Engine 5.8 or later (FSoundModulationParameterSettings::bClampToNormalizedRange does not exist in 5.7); nothing was changed. Call again without it to set the other settings."));
	}

#endif
	// Recorded (Modify) BEFORE any setting is written, so undo restores the previous settings.
	Param->Modify();
	// Each setter is independent. We do not require a particular field —
	// passing only the field you want to change is a valid call (matches the
	// set_control_bus_mix_stage_value pattern in this same file).
	double ValueNormalizedD = 0.0;
	if (Params->TryGetNumberField(TEXT("value_normalized"), ValueNormalizedD))
	{
		Param->Settings.ValueNormalized = (float)ValueNormalizedD;
	}
	bool bHasClamp = false;
	bool ClampValue = false;
	if (Params->TryGetBoolField(TEXT("clamp_to_normalized_range"), ClampValue))
	{
		bHasClamp = true;
#if UE_VERSION_OLDER_THAN(5, 8, 0)
		// Not reached on UE 5.7: clamp_to_normalized_range is refused above, before anything is written.
#else
		Param->Settings.bClampToNormalizedRange = ClampValue;
#endif
	}
	double ValueUnitD = 0.0;
	const bool bHasUnit = Params->TryGetNumberField(TEXT("value_unit"), ValueUnitD);

	if (bHasUnit)
	{
		Param->Settings.ValueUnit = (float)ValueUnitD;
	}

	const bool bSaved = AudioMod_ModifyDirtyAndSave(Param);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("parameter_path"), Param->GetPathName());
	AudioMod_AddParameterSettings(Data, Param);
	// The verdict compares the settings as stored with the ones the request gave.
	const TArray<FString> Mismatched = AudioMod_MismatchedSettings(Params, Data);
	Data->SetArrayField(TEXT("mismatched_settings"), mcp_common::StringsToJson(Mismatched));
	return AudioMod_CheckedSavedReply(Data, Mismatched.IsEmpty(), TEXT("updated"), bSaved,
		TEXT("set_modulation_parameter_settings"));
}

// ---------------------------------------------------------------------------
// get_modulation_parameter_info
// ---------------------------------------------------------------------------
// MCP:get_modulation_parameter_info - Read a sound modulation parameter asset without changing it: its concrete class (e.g. SoundModulationParameterVolume) and its settings, value_normalized (the 0-1 default), clamp_to_normalized_range (left out on Unreal Engine 5.7, which lacks it) and value_unit (the default in the parameter's own unit). Use it to check a parameter before making it a patch output with set_modulation_patch_output_parameter, or after set_properties changed it. A path that does not load as a modulation parameter is an error. Create one with create_modulation_parameter; patches and generators have their own readers: get_sound_modulation_patch_info, get_modulation_generator_info.
//   @param parameter_path - Asset path of the modulation parameter, e.g. "/Game/Audio/Mod/Param_Volume", as create_modulation_parameter returns it (parameter_path).
//   @returns { parameter_path, parameter_class, value_normalized, clamp_to_normalized_range?, value_unit }
TSharedPtr<FJsonObject> HandleGetModulationParameterInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ParameterPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("parameter_path"), ParameterPath)) { return Missing; }

	USoundModulationParameter* Param = LoadObject<USoundModulationParameter>(nullptr, *ParameterPath);
	if (!Param)
	{
		return AudioMod_CannotLoadReply(TEXT("sound modulation parameter"), ParameterPath);
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("parameter_path"), Param->GetPathName());
	Data->SetStringField(TEXT("parameter_class"), Param->GetClass()->GetName());
	AudioMod_AddParameterSettings(Data, Param);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// create_modulation_generator
// ---------------------------------------------------------------------------
// MCP:create_modulation_generator - Creates a modulation generator asset of class LFO, ADEnvelope or EnvelopeFollower at generator_path (or package_path/generator_name), with engine default settings, and saves it; for an LFO it also writes the given waveform, frequency, amplitude, offset and phase (looping on), on a new LFO or overwriting those fields of an existing one. An existing generator with no LFO field given is returned untouched with its own class (not saved). LFO fields with another generator_class or on an existing generator of another class, and an unknown waveform, are errors. Returns generator_path, generator_name, generator_class, settings as stored, created, already_existed, updated, saved. Configure the other classes with set_properties (their Params struct).
//   @param generator_path - Full asset path (e.g. /Game/MyGame/Gen_LFO). Optional when generator_name is given.
//   @param generator_name - Optional asset name, used with package_path when generator_path is absent.
//   @param package_path - Optional folder for generator_name (default /Game/MCP); ignored when generator_path is given.
//   @param generator_class - Concrete class name (case-insensitive). One of: LFO, ADEnvelope, EnvelopeFollower
//   @param waveform - Optional, LFO only: shape, case-insensitive: Sine, UpSaw, DownSaw, Square, Triangle, Exponential, Random (RandomSampleHold). Any other value is an error.
//   @param frequency - Optional, LFO only: frequency in Hz (engine default 1.0).
//   @param amplitude - Optional, LFO only: amplitude (engine default 1.0).
//   @param offset - Optional, LFO only: output offset (engine default 0.0).
//   @param phase - Optional, LFO only: starting phase (engine default 0.0).
//   @returns { generator_path, generator_name, generator_class, settings: {...}, created, already_existed, updated, saved }
TSharedPtr<FJsonObject> HandleCreateModulationGenerator(
	const TSharedPtr<FJsonObject>& Params)
{
	// generator_path, else package_path/generator_name.
	FString GeneratorPath;
	Params->TryGetStringField(TEXT("generator_path"), GeneratorPath);
	FString GeneratorName;
	Params->TryGetStringField(TEXT("generator_name"), GeneratorName);
	FString PackagePath = mcp_common::DefaultAssetFolder();
	Params->TryGetStringField(TEXT("package_path"), PackagePath);
	if (GeneratorPath.IsEmpty())
	{
		if (GeneratorName.IsEmpty())
		{
			return mcp_common::MakeErrorReply(
				TEXT("Missing required parameter: generator_path (or generator_name, with an optional package_path)"));
		}
		GeneratorPath = PackagePath / GeneratorName;
	}
	FString GeneratorClass;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("generator_class"), GeneratorClass)) { return Missing; }

	// USoundModulationGenerator is abstract. Switch over the
	// supported concrete subclasses directly.
	const FString ClassLower = GeneratorClass.ToLower();
	UClass* ConcreteClass = nullptr;
	if      (ClassLower == TEXT("lfo"))              { ConcreteClass = USoundModulationGeneratorLFO::StaticClass(); }
	else if (ClassLower == TEXT("adenvelope"))       { ConcreteClass = USoundModulationGeneratorADEnvelope::StaticClass(); }
	else if (ClassLower == TEXT("envelopefollower")) { ConcreteClass = USoundModulationGeneratorEnvelopeFollower::StaticClass(); }
	if (!ConcreteClass)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Unknown generator_class '%s'. Expected one of: LFO, ADEnvelope, EnvelopeFollower"),
				*GeneratorClass));
	}

	// The optional LFO fields, validated before anything is created or written.
	FString Waveform;
	const bool bHasWaveform = Params->TryGetStringField(TEXT("waveform"), Waveform);
	ESoundModulationLFOShape Shape = ESoundModulationLFOShape::Sine;
	if (bHasWaveform && !AudioMod_ParseLFOShape(Waveform, Shape))
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("Unknown waveform '%s'. Expected one of: Sine, UpSaw, DownSaw, Square, Triangle, Exponential, Random"), *Waveform));
	}
	// Typed probes only: the numbers themselves are written by AudioMod_WriteLFONumbers.
	double LFONumber = 0.0;
	const bool bHasLFOFields = bHasWaveform || Params->TryGetNumberField(TEXT("frequency"), LFONumber)
		|| Params->TryGetNumberField(TEXT("amplitude"), LFONumber) || Params->TryGetNumberField(TEXT("offset"), LFONumber)
		|| Params->TryGetNumberField(TEXT("phase"), LFONumber);
	if (bHasLFOFields && ConcreteClass != USoundModulationGeneratorLFO::StaticClass())
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("waveform, frequency, amplitude, offset and phase apply to generator_class LFO only (got '%s')"), *GeneratorClass));
	}

	// Idempotency probe: an existing generator is returned untouched unless LFO fields were given for it.
	bool bCreated = false;
	USoundModulationGenerator* Gen = LoadObject<USoundModulationGenerator>(nullptr, *GeneratorPath);
	if (Gen && !bHasLFOFields)
	{
		TSharedPtr<FJsonObject> Data = AudioMod_CreatedAssetData(
			Gen, TEXT("generator_path"), TEXT("generator_name"), TEXT("generator_class"), /*bCreated=*/false);
		Data->SetObjectField(TEXT("settings"), AudioMod_GeneratorSettingsJson(Gen, /*bWithShape=*/true));
		Data->SetBoolField(TEXT("updated"), false);
		Data->SetBoolField(TEXT("saved"), false);
		return mcp_common::MakeNoChangeReply(Data, TEXT("LoadObject<USoundModulationGenerator> found a generator at the path"));
	}
	if (Gen && !Gen->IsA<USoundModulationGeneratorLFO>())
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("%s is a %s, not an LFO: waveform, frequency, amplitude, offset and phase cannot be written to it"),
			*GeneratorPath, *Gen->GetClass()->GetName()));
	}
	if (!Gen)
	{
		TSharedPtr<FJsonObject> Error;
		Gen = AudioMod_NewAssetOfClass<USoundModulationGenerator>(
			GeneratorPath, ConcreteClass, TEXT("generator_path"), TEXT("USoundModulationGenerator"), Error);
		if (!Gen)
		{
			return Error;
		}
		bCreated = true;
	}

	if (bHasLFOFields)
	{
		USoundModulationGeneratorLFO* LFO = Cast<USoundModulationGeneratorLFO>(Gen);
		if (!LFO)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("%s is a %s, not an LFO: waveform, frequency, amplitude, offset and phase cannot be written to it"),
				*GeneratorPath, *Gen->GetClass()->GetName()));
		}
		LFO->Modify();
		if (bHasWaveform)
		{
			LFO->Params.Shape = Shape;
		}
		AudioMod_WriteLFONumbers(Params, LFO);
		LFO->Params.bLooping = true;
		LFO->MarkPackageDirty();
	}

	const bool bSaved = mcp_common::SaveAssetPackage(Gen->GetPackage(), Gen);

	TSharedPtr<FJsonObject> Data = AudioMod_CreatedAssetData(
		Gen, TEXT("generator_path"), TEXT("generator_name"), TEXT("generator_class"), bCreated);
	Data->SetObjectField(TEXT("settings"), AudioMod_GeneratorSettingsJson(Gen, /*bWithShape=*/true));
	Data->SetBoolField(TEXT("updated"), bHasLFOFields);
	return mcp_common::MakeSavedReply(Data, bSaved, TEXT("create_modulation_generator"));
}

// ---------------------------------------------------------------------------
// set_modulation_generator_settings
// ---------------------------------------------------------------------------
// MCP:set_modulation_generator_settings - Writes the settings that match the class of a USoundModulationGenerator asset (LFO, ADEnvelope or EnvelopeFollower), in one undo step (undo restores the previous settings), and saves it; params of another class are ignored, and other generator classes and an audio_bus_path that does not load are refused with nothing changed. The LFO shape (waveform) is set with create_modulation_generator. Returns generator_path, generator_class, settings as stored, updated, saved; every given setting of the class is read back (mismatched_settings names any that differ), and a mismatch or a failed save makes success false.
//   @retired set_properties - object_path=<generator>, properties={"Params":{"Frequency":1,"Amplitude":1,"Offset":0,"Phase":0}} (an LFO; ADEnvelope takes AttackTime and DecayTime, EnvelopeFollower AttackTime, ReleaseTime, Gain and AudioBus), clamp=true, save=true
//   @param generator_path - Asset path to the USoundModulationGenerator
//   @param frequency - LFO only: oscillation frequency in Hz (optional float)
//   @param amplitude - LFO only: output amplitude/gain multiplier (optional float)
//   @param offset - LFO only: output offset added to the waveform (optional float)
//   @param phase - LFO only: starting phase in degrees (optional float)
//   @param attack_time - ADEnvelope/EnvelopeFollower: attack interpolation time in seconds (optional float)
//   @param decay_time - ADEnvelope only: decay interpolation time in seconds (optional float)
//   @param release_time - EnvelopeFollower only: release interpolation time in seconds (optional float)
//   @param gain - EnvelopeFollower only: input gain applied before envelope detection (optional float)
//   @param audio_bus_path - EnvelopeFollower only: asset path to the UAudioBus the follower listens to (optional string)
//   @returns { generator_path, generator_class, settings: {...}, mismatched_settings, updated, saved }
TSharedPtr<FJsonObject> HandleSetModulationGeneratorSettings(
	const TSharedPtr<FJsonObject>& Params)
{
	FString GeneratorPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("generator_path"), GeneratorPath)) { return Missing; }

	USoundModulationGenerator* Gen = LoadObject<USoundModulationGenerator>(nullptr, *GeneratorPath);
	if (!Gen)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation generator"), GeneratorPath);
	}

	// Type-specific settings writes. Each block is guarded by a class check
	// so a wrong-class assignment produces an honest error (no silent skip).
	const FString ClassName = Gen->GetClass()->GetName();

	// Refusals first, so a refused call changes nothing: an unsupported class, and (for an envelope follower) an
	// audio_bus_path that does not load.
	USoundModulationGeneratorLFO* LFO = Cast<USoundModulationGeneratorLFO>(Gen);
	USoundModulationGeneratorADEnvelope* AD = Cast<USoundModulationGeneratorADEnvelope>(Gen);
	USoundModulationGeneratorEnvelopeFollower* EF = Cast<USoundModulationGeneratorEnvelopeFollower>(Gen);
	if (!LFO && !AD && !EF)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Unsupported generator class: %s"), *ClassName));
	}
	UAudioBus* FollowedBus = nullptr;
	FString AudioBusPath;
	if (EF && Params->TryGetStringField(TEXT("audio_bus_path"), AudioBusPath) && !AudioBusPath.IsEmpty())
	{
		FollowedBus = LoadObject<UAudioBus>(nullptr, *AudioBusPath);
		if (!FollowedBus)
		{
			return AudioMod_CannotLoadReply(TEXT("UAudioBus"), AudioBusPath);
		}
	}

	// Recorded (Modify) BEFORE any setting is written, so undo restores the previous settings.
	Gen->Modify();
	if (LFO)
	{
		AudioMod_WriteLFONumbers(Params, LFO);
	}
	else if (AD)
	{
		double AttackTime = 0.0, DecayTime = 0.0;
		if (Params->TryGetNumberField(TEXT("attack_time"), AttackTime)) { AD->Params.AttackTime = (float)AttackTime; }
		if (Params->TryGetNumberField(TEXT("decay_time"),  DecayTime))  { AD->Params.DecayTime  = (float)DecayTime; }
	}
	else
	{
		double AttackTime = 0.0, ReleaseTime = 0.0, Gain = 0.0;
		if (Params->TryGetNumberField(TEXT("attack_time"),  AttackTime))  { EF->Params.AttackTime  = (float)AttackTime; }
		if (Params->TryGetNumberField(TEXT("release_time"), ReleaseTime)) { EF->Params.ReleaseTime = (float)ReleaseTime; }
		if (Params->TryGetNumberField(TEXT("gain"),         Gain))        { EF->Params.Gain        = (float)Gain; }
		if (FollowedBus)
		{
			EF->Params.AudioBus = FollowedBus;
		}
	}
	const TSharedPtr<FJsonObject> SettingsObj = AudioMod_GeneratorSettingsJson(Gen, /*bWithShape=*/false);
	// The verdict compares the settings as stored with the ones the request gave for this class.
	TArray<FString> Mismatched = AudioMod_MismatchedSettings(Params, SettingsObj);
	if (FollowedBus && EF->Params.AudioBus != FollowedBus)
	{
		Mismatched.Add(TEXT("audio_bus_path"));
	}

	const bool bSaved = AudioMod_ModifyDirtyAndSave(Gen);

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("generator_path"), Gen->GetPathName());
	Data->SetStringField(TEXT("generator_class"), ClassName);
	Data->SetObjectField(TEXT("settings"), SettingsObj);
	Data->SetArrayField(TEXT("mismatched_settings"), mcp_common::StringsToJson(Mismatched));
	return AudioMod_CheckedSavedReply(Data, Mismatched.IsEmpty(), TEXT("updated"), bSaved,
		TEXT("set_modulation_generator_settings"));
}

// ---------------------------------------------------------------------------
// get_modulation_generator_info
// ---------------------------------------------------------------------------
// MCP:get_modulation_generator_info - Read the class and settings of a USoundModulationGenerator asset without changing it. settings depend on the class: LFO gives shape, frequency, amplitude, offset and phase; ADEnvelope gives attack_time and decay_time; EnvelopeFollower gives attack_time, release_time, gain and audio_bus_path (empty when no audio bus is set); any other generator class gives an empty settings object. Use it to check create_modulation_generator or a set_properties write; for a modulation parameter use get_modulation_parameter_info, for a control bus get_control_bus_info, for a patch get_sound_modulation_patch_info. A path that does not load as a modulation generator is an error.
//   @param generator_path - Asset path of the generator, e.g. "/Game/Audio/Mod/LFO_Wobble", as create_modulation_generator returns it.
//   @returns { generator_path, generator_class, settings: {...} }
TSharedPtr<FJsonObject> HandleGetModulationGeneratorInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	FString GeneratorPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("generator_path"), GeneratorPath)) { return Missing; }

	USoundModulationGenerator* Gen = LoadObject<USoundModulationGenerator>(nullptr, *GeneratorPath);
	if (!Gen)
	{
		return AudioMod_CannotLoadReply(TEXT("modulation generator"), GeneratorPath);
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("generator_path"), Gen->GetPathName());
	Data->SetStringField(TEXT("generator_class"), Gen->GetClass()->GetName());
	Data->SetObjectField(TEXT("settings"), AudioMod_GeneratorSettingsJson(Gen, /*bWithShape=*/true));
	return mcp_common::MakeOkReply(Data);
}

const McpCommandFamilies::FRegistrar Registration =
{
	{ TEXT("add_bus_to_mix"), &HandleAddBusToMix },
	{ TEXT("add_modulation_input_to_patch"), &HandleAddModulationInputToPatch },
	{ TEXT("create_control_bus"), &HandleCreateControlBus },
	{ TEXT("create_control_bus_mix"), &HandleCreateControlBusMix },
	{ TEXT("create_modulation_generator"), &HandleCreateModulationGenerator },
	{ TEXT("create_modulation_parameter"), &HandleCreateModulationParameter },
	{ TEXT("create_sound_modulation_patch"), &HandleCreateSoundModulationPatch },
	{ TEXT("get_control_bus_mix_info"), &HandleGetControlBusMixInfo },
	{ TEXT("get_modulation_generator_info"), &HandleGetModulationGeneratorInfo },
	{ TEXT("get_control_bus_info"), &HandleGetModulationInfo },
	{ TEXT("get_modulation_parameter_info"), &HandleGetModulationParameterInfo },
	{ TEXT("get_sound_modulation_patch_info"), &HandleGetSoundModulationPatchInfo },
	{ TEXT("remove_bus_from_mix"), &HandleRemoveBusFromMix },
	{ TEXT("remove_modulation_input_from_patch"), &HandleRemoveModulationInputFromPatch },
	{ TEXT("set_control_bus_mix_stage_value"), &HandleSetControlBusMixStageValue },
	{ TEXT("set_control_bus_value"), &HandleSetControlBusValue },
	{ TEXT("set_modulation_generator_settings"), &HandleSetModulationGeneratorSettings },
	{ TEXT("set_modulation_parameter_settings"), &HandleSetModulationParameterSettings },
	{ TEXT("set_modulation_patch_bypass"), &HandleSetModulationPatchBypass },
	{ TEXT("set_modulation_patch_output_parameter"), &HandleSetModulationPatchOutputParameter },
};
} // namespace UEAgentAudioModulationCommands
