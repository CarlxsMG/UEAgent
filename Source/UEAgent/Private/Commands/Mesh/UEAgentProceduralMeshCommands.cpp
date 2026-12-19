// Copyright (c) 2026 CarlxsMG.

#include "Mcp/McpCommandFamilies.h"
#include "Commands/Common/McpCommonUtils.h"

#include "ActorEditorUtils.h"
#include "Editor.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "KismetProceduralMeshLibrary.h"
#include "ProceduralMeshComponent.h"
#include "ScopedTransaction.h"

/**
 * Procedural Mesh Component commands.
 *
 * Wraps the engine's ProceduralMeshComponent plugin (UProceduralMeshComponent
 * + UKismetProceduralMeshLibrary) so an LLM can author mesh sections at
 * runtime: spawn a procedural mesh component on an actor, generate the
 * canonical box / grid geometry, push it into a section, update, clear or
 * hide sections, read back section info and raw data, slice the mesh with a
 * plane, assign materials and remove the component.
 *
 * All commands are headless-safe: no PIE, no render — they work on the
 * component and its CPU-side section buffers (FProcMeshSection). The
 * procedural mesh does not require a /Game asset; sections are built
 * in-memory and the component renders them when added to the world.
 */
namespace UEAgentProceduralMeshCommands
{

// MCP-DOMAIN: Mesh

namespace
{
	UProceduralMeshComponent* ResolvePMC(UWorld* World, const FString& ActorLabel, int32 ComponentIndex)
	{
		AActor* Actor = mcp_common::FindActorByLabel(World, ActorLabel);
		if (!Actor) { return nullptr; }
		TArray<UProceduralMeshComponent*> PMCs;
		Actor->GetComponents<UProceduralMeshComponent>(PMCs);
		if (!PMCs.IsValidIndex(ComponentIndex)) { return nullptr; }
		return PMCs[ComponentIndex];
	}

	bool ReadVectorArray(const TSharedPtr<FJsonObject>& Params, const TCHAR* Field, TArray<FVector>& Out)
	{
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (!Params->TryGetArrayField(Field, Arr) || !Arr) { return false; }
		Out.Reset();
		Out.Reserve(Arr->Num());
		for (const TSharedPtr<FJsonValue>& V : *Arr)
		{
			const TArray<TSharedPtr<FJsonValue>>* Triple = nullptr;
			if (V->TryGetArray(Triple) && Triple && Triple->Num() == 3)
			{
				Out.Emplace((*Triple)[0]->AsNumber(), (*Triple)[1]->AsNumber(), (*Triple)[2]->AsNumber());
			}
		}
		return Out.Num() > 0;
	}

	/** The PMC ComponentIndex of the editor-world actor labelled ActorLabel; on failure returns nullptr and fills OutError. */
	UProceduralMeshComponent* ProceduralMesh_FindComponent(const FString& ActorLabel, int32 ComponentIndex,
		TSharedPtr<FJsonObject>& OutError)
	{
		UWorld* World = nullptr;
		if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(World))
		{
			OutError = NoWorld;
			return nullptr;
		}
		UProceduralMeshComponent* PMC = ResolvePMC(World, ActorLabel, ComponentIndex);
		if (!PMC)
		{
			OutError = mcp_common::MakeErrorReply(
				FString::Printf(TEXT("No UProceduralMeshComponent on actor '%s' at index %d"),
					*ActorLabel, ComponentIndex));
		}
		return PMC;
	}

	/**
	 * The optional "section_index" param into OutSectionIndex, which keeps its default when the param is absent;
	 * null on success, else the error reply. It is read as a double because the int32 read fails on a number outside
	 * int32 and leaves the default in place, so such an index would silently act on section 0 (on every section, for
	 * clear_procedural_mesh).
	 */
	TSharedPtr<FJsonObject> ProceduralMesh_ReadSectionIndex(const TSharedPtr<FJsonObject>& Params, int32& OutSectionIndex)
	{
		double SectionIndexD = 0.0;
		if (Params->TryGetNumberField(TEXT("section_index"), SectionIndexD))
		{
			if (SectionIndexD < TNumericLimits<int32>::Min() || SectionIndexD > TNumericLimits<int32>::Max())
			{
				return mcp_common::MakeErrorReply(
					FString::Printf(TEXT("section_index %g is out of range; nothing was changed"), SectionIndexD));
			}
			OutSectionIndex = static_cast<int32>(SectionIndexD);
		}
		return nullptr;
	}

	/**
	 * Null when SectionIndex is >= 0; otherwise the error reply. UProceduralMeshComponent indexes its section array
	 * with the raw value after checking only the upper bound, so a negative index reads out of bounds and crashes.
	 */
	TSharedPtr<FJsonObject> ProceduralMesh_CheckSectionIndex(int32 SectionIndex)
	{
		if (SectionIndex < 0)
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("section_index must be >= 0 (got %d)"), SectionIndex));
		}
		return nullptr;
	}

	/**
	 * Null when SectionIndex names an existing section of PMC or the next new one (the section count); otherwise the
	 * error reply. CreateMeshSection grows the section array to SectionIndex + 1, so an index far past the end
	 * allocates that many empty sections: about 1e8 runs the editor out of memory and 2147483647 overflows the size.
	 */
	TSharedPtr<FJsonObject> ProceduralMesh_CheckNewSectionIndex(const UProceduralMeshComponent* PMC, int32 SectionIndex,
		const FString& ActorLabel)
	{
		const int32 NumSections = PMC->GetNumSections();
		if (SectionIndex > NumSections)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("section_index %d is past the end (num_sections=%d) on actor '%s': name an existing section to replace it, or %d to append a new one; nothing was changed"),
				SectionIndex, NumSections, *ActorLabel, NumSections));
		}
		return nullptr;
	}

	/**
	 * The most vertices create_procedural_grid_mesh builds (1000 x 1000). A grid vertex costs about 300 bytes: its
	 * position, UV and share of six triangle indices in CreateGridMeshWelded's arrays, the FProcMeshVertex and indices
	 * of the section copy CreateMeshSection makes, and the render proxy's buffers. So one call stays near 300 MB, and
	 * every index CreateGridMeshWelded computes stays far inside int32.
	 */
	constexpr int32 ProceduralMesh_MaxGridVertices = 1000000;

	/**
	 * Null when a grid of NumX by NumY vertices (read as doubles, so a number outside int32 is refused instead of
	 * failing the int32 read and silently keeping the default) may be built; otherwise the error reply.
	 * CreateGridMeshWelded builds NumX * NumY vertices once both are 2 or more (below that, no geometry at all); past
	 * ProceduralMesh_MaxGridVertices one call would exhaust memory or overflow the int32 indices it computes.
	 */
	TSharedPtr<FJsonObject> ProceduralMesh_CheckGridSize(double NumX, double NumY)
	{
		auto OutOfInt32 = [](double Value)
		{
			return Value < TNumericLimits<int32>::Min() || Value > TNumericLimits<int32>::Max();
		};
		if (OutOfInt32(NumX))
		{
			return mcp_common::MakeErrorReply(FString::Printf(TEXT("num_x %g is out of range; nothing was changed"), NumX));
		}
		if (OutOfInt32(NumY))
		{
			return mcp_common::MakeErrorReply(FString::Printf(TEXT("num_y %g is out of range; nothing was changed"), NumY));
		}
		// The counts the handler passes on are these, truncated to int32 as it does.
		const int32 CountX = static_cast<int32>(NumX);
		const int32 CountY = static_cast<int32>(NumY);
		if (CountX >= 2 && CountY >= 2 && static_cast<int64>(CountX) * CountY > ProceduralMesh_MaxGridVertices)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("num_x * num_y must be at most %d vertices (got %d x %d); nothing was changed"),
				ProceduralMesh_MaxGridVertices, CountX, CountY));
		}
		return nullptr;
	}

	/**
	 * The reply of a CreateMeshSection call that wrote NumVertices vertices and NumIndices triangle indices into
	 * SectionIndex: the section is read back, and success needs it to hold exactly those counts with the requested
	 * collision flag. vertex_count and triangle_count are the section's own.
	 */
	TSharedPtr<FJsonObject> ProceduralMesh_SectionWrittenReply(UProceduralMeshComponent* PMC, const TCHAR* Command,
		const TSharedPtr<FJsonObject>& Data, int32 SectionIndex, int32 NumVertices, int32 NumIndices, bool bCreateCollision)
	{
		const FProcMeshSection* Written = PMC->GetProcMeshSection(SectionIndex);
		const int32 ReadVertices = Written != nullptr ? Written->ProcVertexBuffer.Num() : 0;
		const int32 ReadIndices = Written != nullptr ? Written->ProcIndexBuffer.Num() : 0;
		const bool bWritten = Written != nullptr && ReadVertices == NumVertices && ReadIndices == NumIndices
			&& Written->bEnableCollision == bCreateCollision;
		Data->SetNumberField(TEXT("vertex_count"), ReadVertices);
		Data->SetNumberField(TEXT("triangle_count"), ReadIndices / 3);
		Data->SetNumberField(TEXT("total_sections"), PMC->GetNumSections());
		return mcp_common::MakeOutcomeReply(Data, bWritten, bWritten ? FString() : FString::Printf(
			TEXT("%s: section %d reads %s%d vertices and %d triangle indices after writing %d and %d with collision %s"),
			Command, SectionIndex, Written != nullptr ? TEXT("") : TEXT("missing, "), ReadVertices, ReadIndices,
			NumVertices, NumIndices, bCreateCollision ? TEXT("on") : TEXT("off")));
	}

	/** A reply payload that starts with actor_label and section_index. */
	TSharedPtr<FJsonObject> ProceduralMesh_NewSectionData(const FString& ActorLabel, int32 SectionIndex)
	{
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		Data->SetStringField(TEXT("actor_label"), ActorLabel);
		Data->SetNumberField(TEXT("section_index"), SectionIndex);
		return Data;
	}
}

// ---------------------------------------------------------------------------
// create_procedural_mesh_component {actor_label, location?=[x,y,z]}
//   Spawns a bare AActor in the editor world with a fresh UProceduralMeshComponent as its root
//   (a bare AActor has no root, and an actor without one drops its spawn location), as an instance
//   component in one undo step. Returns the component index (0) the next commands address.
// ---------------------------------------------------------------------------
// MCP:create_procedural_mesh_component - Spawn a bare AActor labelled actor_label in the editor world with a new UProceduralMeshComponent as its root, the target the procedural-mesh tools find by label; spawn_actor has no bare actor, and add_component_to_actor adds a PMC to an existing one. The new actor stands at location (the origin when omitted; a location that is not 3 numbers is refused) and the PMC is an instance component, so save_level keeps both; one undo step, the level marked dirty, not saved. Idempotent: an actor already labelled actor_label that has a PMC is returned with reused:true and is not moved (location in the reply is where it stands). A label held by an actor WITHOUT a PMC is an error, since the procedural-mesh tools would find that actor first, and so is a label that is "None" or blank; nothing is spawned then. The result is read back: the call fails when actor_label does not lead those tools to this registered component, or a new actor does not stand at location.
//   @param actor_label - Editor label for the new actor; the procedural-mesh tools find the actor by it. An actor that already carries it is reused when it has a PMC and refused when it has none (those tools would find it first); a label that is not a valid actor label ("None", blank) is refused. Nothing is spawned on a refusal.
//   @param location - Optional [x, y, z] world location of a new actor; defaults to (0,0,0). A reused actor is not moved.
//   @returns { actor_label: string, actor_name: string, component_name: string, component_index: int, section_count: int, reused: bool, location: [number, number, number] }

TSharedPtr<FJsonObject> HandleCreateProceduralMeshComponent(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	// SetActorLabel trims, so the label is looked up as it will be stored.
	ActorLabel.TrimStartAndEndInline();
	UWorld* World = nullptr;
	if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(World)) { return NoWorld; }
	// The dispatch refuses a location of another shape before this runs (it is a vector param).
	const FVector Location = mcp_common::ReadJsonVector(Params, TEXT("location"));

	// What the reply reports, read back from the actor. Success is read back too: the label leads the procedural-mesh
	// tools (the first PMC of the first actor with the label) to this component, registered with the world, and a new
	// actor stands at ExpectedLocation (null for a reused actor, which is not moved).
	auto MakeReply = [World, &ActorLabel](AActor* Host, UProceduralMeshComponent* Mesh, bool bReused, const FVector* ExpectedLocation)
	{
		TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
		Data->SetStringField(TEXT("actor_label"), Host->GetActorLabel());
		Data->SetStringField(TEXT("actor_name"), Host->GetName());
		Data->SetStringField(TEXT("component_name"), Mesh->GetName());
		Data->SetNumberField(TEXT("component_index"), 0);
		Data->SetNumberField(TEXT("section_count"), Mesh->GetNumSections());
		Data->SetBoolField(TEXT("reused"), bReused);
		Data->SetArrayField(TEXT("location"), mcp_common::VectorToJsonArray(Host->GetActorLocation()));
		const bool bReachable = ResolvePMC(World, ActorLabel, 0) == Mesh && Mesh->IsRegistered();
		const bool bPlaced = ExpectedLocation == nullptr || Host->GetActorLocation().Equals(*ExpectedLocation, 0.01);
		FString Error;
		if (!bReachable)
		{
			Error = FString::Printf(TEXT("create_procedural_mesh_component: actor_label '%s' does not lead to component %s of actor %s when read back (another actor has the label, the label was not stored, or the component is not registered)"),
				*ActorLabel, *Mesh->GetName(), *Host->GetName());
		}
		else if (!bPlaced)
		{
			Error = FString::Printf(TEXT("create_procedural_mesh_component: actor %s stands at %s, not at the requested location %s"),
				*Host->GetName(), *Host->GetActorLocation().ToString(), *ExpectedLocation->ToString());
		}
		return mcp_common::MakeOutcomeReply(Data, bReachable && bPlaced, Error);
	};

	// Idempotency: an actor with this label that already has a PMC is returned as it is, not moved. One WITHOUT a
	// PMC is refused: the procedural-mesh tools take the first actor with the label, so a second one would be
	// unreachable.
	if (AActor* Existing = mcp_common::FindActorByLabel(World, ActorLabel))
	{
		TArray<UProceduralMeshComponent*> ExistingPMCs;
		Existing->GetComponents<UProceduralMeshComponent>(ExistingPMCs);
		if (ExistingPMCs.Num() == 0)
		{
			return mcp_common::MakeErrorReply(FString::Printf(
				TEXT("actor_label '%s' is already the label of actor %s (%s), which has no procedural mesh component; the procedural-mesh tools find the first actor with a label, so pick another label. Nothing was spawned."),
				*ActorLabel, *Existing->GetName(), *Existing->GetClass()->GetName()));
		}
		return MakeReply(Existing, ExistingPMCs[0], true, nullptr);
	}
	// SetActorLabel only logs a label it rejects, which would leave an actor no procedural-mesh tool can find.
	FText LabelError;
	if (!FActorEditorUtils::ValidateActorName(FText::FromString(ActorLabel), LabelError))
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("actor_label '%s' is not a valid actor label: %s; nothing was spawned."), *ActorLabel, *LabelError.ToString()));
	}

	// One undo step: the spawn records the level, and Modify the actor before the component joins it.
	const FScopedTransaction Transaction(NSLOCTEXT("UEAgent", "CreateProceduralMeshComponent", "Create Procedural Mesh Component (MCP)"));

	FActorSpawnParameters SpawnParams;
	SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	AActor* Actor = World->SpawnActor<AActor>(AActor::StaticClass(), Location, FRotator::ZeroRotator, SpawnParams);
	if (!Actor)
	{
		return mcp_common::MakeErrorReply(TEXT("Failed to spawn actor"));
	}
	Actor->Modify();
	Actor->SetActorLabel(ActorLabel);

	// The actor is new and bare, so the name is free.
	UProceduralMeshComponent* PMC = NewObject<UProceduralMeshComponent>(Actor, UProceduralMeshComponent::StaticClass(),
		TEXT("ProceduralMesh"), RF_Transactional);
	if (!PMC)
	{
		return mcp_common::MakeErrorReply(TEXT("Failed to create UProceduralMeshComponent"));
	}
	// The root carries the actor's transform: the location SpawnActor could not place on a rootless actor goes on it.
	// An instance component, as the editor's Add Component makes one, so the level saves it with the actor.
	PMC->CreationMethod = EComponentCreationMethod::Instance;
	Actor->SetRootComponent(PMC);
	PMC->SetRelativeLocation(Location);
	Actor->AddInstanceComponent(PMC);
	PMC->RegisterComponent();

	return MakeReply(Actor, PMC, false, &Location);
}

// ---------------------------------------------------------------------------
// create_procedural_box_mesh {actor_label, component_index?, section_index?,
//   box_radius?=[x,y,z], create_collision?=false}
//   Generates a box mesh with UKismetProceduralMeshLibrary::GenerateBoxMesh
//   and pushes it into the procedural mesh component as one section.
// ---------------------------------------------------------------------------
// MCP:create_procedural_box_mesh - Generate a box mesh via UKismetProceduralMeshLibrary::GenerateBoxMesh and push it into a procedural mesh component as a single section: section_index replaces an existing section, or equals the section count to append a new one. A negative section_index, or one past the section count, is an error checked before anything changes. The section is read back: vertex_count and triangle_count are its own, and the call fails when they, or its collision flag, differ from what was written.
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param section_index - Optional target section index, 0 to the current section count (which appends a new section); defaults to 0
//   @param box_radius - Optional [x, y, z] half-extents; defaults to (50, 50, 50)
//   @param create_collision - Optional bool; defaults to false
//   @returns { actor_label: string, section_index: int, vertex_count: int, triangle_count: int, total_sections: int }

TSharedPtr<FJsonObject> HandleCreateProceduralBoxMesh(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);
	int32 SectionIndex = 0;
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_ReadSectionIndex(Params, SectionIndex)) { return BadIndex; }
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckSectionIndex(SectionIndex)) { return BadIndex; }
	bool bCreateCollision = false;
	Params->TryGetBoolField(TEXT("create_collision"), bCreateCollision);

	FVector BoxRadius(50.f, 50.f, 50.f);
	{
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (Params->TryGetArrayField(TEXT("box_radius"), Arr) && Arr && Arr->Num() == 3)
		{
			BoxRadius.X = (*Arr)[0]->AsNumber();
			BoxRadius.Y = (*Arr)[1]->AsNumber();
			BoxRadius.Z = (*Arr)[2]->AsNumber();
		}
	}

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckNewSectionIndex(PMC, SectionIndex, ActorLabel)) { return BadIndex; }

	TArray<FVector> Vertices;
	TArray<int32> Triangles;
	TArray<FVector> Normals;
	TArray<FVector2D> UVs;
	TArray<FProcMeshTangent> Tangents;
	UKismetProceduralMeshLibrary::GenerateBoxMesh(BoxRadius, Vertices, Triangles, Normals, UVs, Tangents);

	PMC->CreateMeshSection_LinearColor(SectionIndex, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), Tangents, bCreateCollision);

	return ProceduralMesh_SectionWrittenReply(PMC, TEXT("create_procedural_box_mesh"),
		ProceduralMesh_NewSectionData(ActorLabel, SectionIndex), SectionIndex, Vertices.Num(), Triangles.Num(), bCreateCollision);
}

// ---------------------------------------------------------------------------
// create_procedural_grid_mesh {actor_label, component_index?, section_index?,
//   num_x?=10, num_y?=10, grid_spacing?=16.0, create_collision?=false}
// ---------------------------------------------------------------------------
// MCP:create_procedural_grid_mesh - Build a flat welded grid of num_x by num_y vertices spaced grid_spacing apart, centred on the component origin in its XY plane with 0-1 UVs and +Z normals, and write it into section_index of a UProceduralMeshComponent on an editor-world actor found by label, replacing that section if it exists, or appending a new one when section_index equals the section count. A missing actor or component, or a section_index that is negative or past the section count, is an error checked before anything changes. num_x * num_y is capped at 1,000,000 vertices (1000 x 1000) because each grid vertex costs about 300 bytes across the generated arrays, the section copy and the render buffers, so one call stays near 300 MB with every index far inside int32; a larger grid, or a count outside int32, is an error too. Transient: nothing is marked dirty, saved or undoable. The section is read back: vertex_count and triangle_count are its own, and the call fails when they, or its collision flag, differ from what was written. Add the component with create_procedural_mesh_component first; create_procedural_box_mesh builds a box.
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param section_index - Optional target section index, 0 to the current section count (which appends a new section); defaults to 0
//   @param num_x - Optional vertex count along X (the grid has num_x - 1 cells; below 2 there is no geometry); defaults to 10; num_x * num_y at most 1000000
//   @param num_y - Optional vertex count along Y (the grid has num_y - 1 cells; below 2 there is no geometry); defaults to 10; num_x * num_y at most 1000000
//   @param grid_spacing - Optional grid cell size in world units; defaults to 16.0
//   @param create_collision - Optional bool; defaults to false
//   @returns { actor_label: string, section_index: int, vertex_count: int, triangle_count: int, total_sections: int }

TSharedPtr<FJsonObject> HandleCreateProceduralGridMesh(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);
	int32 SectionIndex = 0;
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_ReadSectionIndex(Params, SectionIndex)) { return BadIndex; }
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckSectionIndex(SectionIndex)) { return BadIndex; }
	double NumXD = 10.0;
	Params->TryGetNumberField(TEXT("num_x"), NumXD);
	double NumYD = 10.0;
	Params->TryGetNumberField(TEXT("num_y"), NumYD);
	if (TSharedPtr<FJsonObject> BadSize = ProceduralMesh_CheckGridSize(NumXD, NumYD)) { return BadSize; }
	const int32 NumX = static_cast<int32>(NumXD);
	const int32 NumY = static_cast<int32>(NumYD);
	double GridSpacing = 16.0;
	Params->TryGetNumberField(TEXT("grid_spacing"), GridSpacing);
	bool bCreateCollision = false;
	Params->TryGetBoolField(TEXT("create_collision"), bCreateCollision);

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckNewSectionIndex(PMC, SectionIndex, ActorLabel)) { return BadIndex; }

	TArray<int32> Triangles;
	TArray<FVector> Vertices;
	TArray<FVector2D> UVs;
	UKismetProceduralMeshLibrary::CreateGridMeshWelded(NumX, NumY, Triangles, Vertices, UVs,
		static_cast<float>(GridSpacing));

	// Welded grid has no per-vertex normals — UKismetProceduralMeshLibrary
	// supplies UVs but not normals/tangents. Pass empty normals; PMC allows
	// that (it will recompute internally as needed).
	TArray<FVector> Normals;
	TArray<FProcMeshTangent> Tangents;
	PMC->CreateMeshSection_LinearColor(SectionIndex, Vertices, Triangles, Normals, UVs,
		TArray<FLinearColor>(), Tangents, bCreateCollision);

	return ProceduralMesh_SectionWrittenReply(PMC, TEXT("create_procedural_grid_mesh"),
		ProceduralMesh_NewSectionData(ActorLabel, SectionIndex), SectionIndex, Vertices.Num(), Triangles.Num(), bCreateCollision);
}

// ---------------------------------------------------------------------------
// set_procedural_mesh_section_vertices {actor_label, component_index?,
//   section_index?, vertices?=[[x,y,z],...]}
//   Updates an existing section in-place (same topology, new positions).
// ---------------------------------------------------------------------------
// MCP:set_procedural_mesh_section_vertices - Move the vertices of an existing section of a UProceduralMeshComponent on an editor-world actor found by label: vertices sets every position in order, while triangles, normals, UVs, colors and tangents stay as they were (normals are not recomputed). When the section has collision its collision vertices follow, and the component bounds are rebuilt. Sending the same positions again leaves the section as it was, so the call is idempotent. The positions are read back: the call fails when any vertex is not where it was sent (mismatched_vertex_count). A missing actor or component, a negative or nonexistent section, an empty vertices array or a count different from the section's is an error before anything changes. Transient: nothing is marked dirty, saved or undoable. New geometry or topology: create_procedural_box_mesh, create_procedural_grid_mesh; read the section back: get_procedural_mesh_section_data; counts: get_procedural_mesh_info.
//   @renamed-from update_procedural_mesh_section
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param section_index - Optional target section index (>= 0); defaults to 0
//   @param vertices - Required [[x, y, z], ...] array in component space with the same vertex count as the existing section; an entry that is not a 3-element array is skipped before the count is compared
//   @returns { actor_label: string, section_index: int, vertex_count: int, mismatched_vertex_count: int }

TSharedPtr<FJsonObject> HandleUpdateProceduralMeshSection(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);
	int32 SectionIndex = 0;
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_ReadSectionIndex(Params, SectionIndex)) { return BadIndex; }
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckSectionIndex(SectionIndex)) { return BadIndex; }

	// A typed read first, so the catalog publishes vertices as the required array it is.
	const TArray<TSharedPtr<FJsonValue>>* VerticesJson = nullptr;
	if (!Params->TryGetArrayField(TEXT("vertices"), VerticesJson))
	{
		return mcp_common::MissingParameterReply(TEXT("vertices"));
	}
	TArray<FVector> Vertices;
	if (!ReadVectorArray(Params, TEXT("vertices"), Vertices))
	{
		return mcp_common::MakeErrorReply(
			TEXT("vertices array of [x,y,z] triples is required"));
	}

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }

	const FProcMeshSection* Existing = PMC->GetProcMeshSection(SectionIndex);
	if (!Existing)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Section %d does not exist on actor '%s'"),
				SectionIndex, *ActorLabel));
	}
	if (Vertices.Num() != Existing->ProcVertexBuffer.Num())
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Vertex count mismatch: supplied %d, section has %d"),
				Vertices.Num(), Existing->ProcVertexBuffer.Num()));
	}

	TArray<FVector> Normals;
	TArray<FVector2D> UVs;
	PMC->UpdateMeshSection_LinearColor(SectionIndex, Vertices, Normals, UVs,
		TArray<FLinearColor>(), TArray<FProcMeshTangent>(), false);

	// Read the section back: every vertex stands where it was sent.
	const FProcMeshSection* Updated = PMC->GetProcMeshSection(SectionIndex);
	int32 Mismatched = Vertices.Num();
	if (Updated != nullptr && Updated->ProcVertexBuffer.Num() == Vertices.Num())
	{
		Mismatched = 0;
		for (int32 VertexIndex = 0; VertexIndex < Vertices.Num(); ++VertexIndex)
		{
			Mismatched += Updated->ProcVertexBuffer[VertexIndex].Position.Equals(Vertices[VertexIndex], 1e-3) ? 0 : 1;
		}
	}
	const bool bUpdated = Mismatched == 0;

	TSharedPtr<FJsonObject> Data = ProceduralMesh_NewSectionData(ActorLabel, SectionIndex);
	Data->SetNumberField(TEXT("vertex_count"), Updated != nullptr ? Updated->ProcVertexBuffer.Num() : 0);
	Data->SetNumberField(TEXT("mismatched_vertex_count"), Mismatched);
	return mcp_common::MakeOutcomeReply(Data, bUpdated, bUpdated ? FString() : FString::Printf(
		TEXT("set_procedural_mesh_section_vertices: %d of the %d vertices of section %d on actor '%s' read back away from the positions sent"),
		Mismatched, Vertices.Num(), SectionIndex, *ActorLabel));
}

// ---------------------------------------------------------------------------
// clear_procedural_mesh {actor_label, component_index?, section_index?=ALL}
//   If section_index is supplied, clear that section; otherwise clear all.
// ---------------------------------------------------------------------------
// MCP:clear_procedural_mesh - Empty the geometry of one section, or drop every section, of a UProceduralMeshComponent on an editor-world actor found by label, then rebuild its bounds and collision. A single cleared section keeps its slot (remaining_sections unchanged); with section_index omitted or -1 all sections go. The component is read back: the call fails when the section still holds geometry, or any section is left after clearing all. Transient: nothing is marked dirty, saved or undoable. A missing actor or component_index is an error, and so is a section_index past the end or below -1. remove_procedural_mesh_component deletes the component itself.
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param section_index - Optional 0-based section to empty; omit it, or pass -1, to drop all sections
//   @returns { actor_label: string, section_cleared: int, remaining_sections: int }

TSharedPtr<FJsonObject> HandleClearProceduralMesh(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);
	int32 SectionIndex = INDEX_NONE;
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_ReadSectionIndex(Params, SectionIndex)) { return BadIndex; }
	// -1 (INDEX_NONE) means every section; any other negative index would crash ClearMeshSection.
	if (SectionIndex != INDEX_NONE)
	{
		if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckSectionIndex(SectionIndex)) { return BadIndex; }
	}

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }

	// ClearMeshSection ignores an index past the end without a word; it is refused like the other section commands do.
	if (SectionIndex != INDEX_NONE && SectionIndex >= PMC->GetNumSections())
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Section index %d out of range (num_sections=%d) on actor '%s'"),
				SectionIndex, PMC->GetNumSections(), *ActorLabel));
	}

	if (SectionIndex == INDEX_NONE)
	{
		PMC->ClearAllMeshSections();
	}
	else
	{
		PMC->ClearMeshSection(SectionIndex);
	}

	// Read back: no section is left, or the cleared one holds no vertex or index.
	bool bCleared = false;
	if (SectionIndex == INDEX_NONE)
	{
		bCleared = PMC->GetNumSections() == 0;
	}
	else
	{
		const FProcMeshSection* Cleared = PMC->GetProcMeshSection(SectionIndex);
		bCleared = Cleared != nullptr && Cleared->ProcVertexBuffer.Num() == 0 && Cleared->ProcIndexBuffer.Num() == 0;
	}

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("actor_label"), ActorLabel);
	Data->SetNumberField(TEXT("section_cleared"), SectionIndex);
	Data->SetNumberField(TEXT("remaining_sections"), PMC->GetNumSections());
	const FString Leftover = SectionIndex == INDEX_NONE
		? FString::Printf(TEXT("%d section(s) are still there"), PMC->GetNumSections())
		: FString::Printf(TEXT("section %d still holds geometry"), SectionIndex);
	return mcp_common::MakeOutcomeReply(Data, bCleared, bCleared ? FString() : FString::Printf(
		TEXT("clear_procedural_mesh: %s on actor '%s' after the clear"), *Leftover, *ActorLabel));
}

// ---------------------------------------------------------------------------
// get_procedural_mesh_info {actor_label, component_index?}
// ---------------------------------------------------------------------------
// MCP:get_procedural_mesh_info - Read a summary of one procedural mesh component on an editor-world actor, without changing it: the section count, two collision settings (use_complex_as_simple_collision, use_async_cooking) and, per section, its index, vertex and triangle counts, whether it is visible and whether it has collision. Use it to find the section_index the section tools take, and to check that geometry landed after create_procedural_box_mesh, create_procedural_grid_mesh or set_procedural_mesh_section_vertices; for the raw positions, normals and UVs of one section use get_procedural_mesh_section_data. An actor with no such label, or one with no procedural mesh component at component_index, is an error. Editor world only, not PIE.
//   @param actor_label - Editor label of the actor carrying the component (whole label, case-insensitive; the object name is not matched), as create_procedural_mesh_component set it, e.g. "ProcMeshActor".
//   @param component_index - Optional 0-based index among the actor's procedural mesh components, in component order (default 0); most actors have only one.
//   @returns { actor_label: string, num_sections: int, use_complex_as_simple_collision: bool, use_async_cooking: bool, sections: [{ index: int, vertex_count: int, triangle_count: int, visible: bool, collision_enabled: bool }] }

TSharedPtr<FJsonObject> HandleGetProceduralMeshInfo(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("actor_label"), ActorLabel);
	Data->SetNumberField(TEXT("num_sections"), PMC->GetNumSections());
	Data->SetBoolField(TEXT("use_complex_as_simple_collision"), PMC->bUseComplexAsSimpleCollision);
	Data->SetBoolField(TEXT("use_async_cooking"), PMC->bUseAsyncCooking);

	TArray<TSharedPtr<FJsonValue>> SectionArr;
	for (int32 i = 0; i < PMC->GetNumSections(); ++i)
	{
		const FProcMeshSection* Section = PMC->GetProcMeshSection(i);
		TSharedPtr<FJsonObject> SectionObj = MakeShared<FJsonObject>();
		SectionObj->SetNumberField(TEXT("index"), i);
		SectionObj->SetNumberField(TEXT("vertex_count"), Section ? Section->ProcVertexBuffer.Num() : 0);
		SectionObj->SetNumberField(TEXT("triangle_count"), Section ? Section->ProcIndexBuffer.Num() / 3 : 0);
		SectionObj->SetBoolField(TEXT("visible"), PMC->IsMeshSectionVisible(i));
		SectionObj->SetBoolField(TEXT("collision_enabled"), Section ? Section->bEnableCollision : false);
		SectionArr.Add(MakeShared<FJsonValueObject>(SectionObj));
	}
	Data->SetArrayField(TEXT("sections"), SectionArr);
	return mcp_common::MakeOkReply(Data);
}

// ---------------------------------------------------------------------------
// Section visibility, raw section readback, slice.
// ---------------------------------------------------------------------------

// MCP:set_procedural_mesh_section_visible - Toggle the visibility of a single section on a procedural mesh component. Idempotent: sets the section's bSectionVisible flag directly. visible is read back from the section; the call fails when it differs from the request.
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param section_index - Target section index; defaults to 0
//   @param visible - Required bool; new visibility for the section
//   @returns { actor_label: string, section_index: int, visible: bool, total_sections: int }

TSharedPtr<FJsonObject> HandleSetProceduralMeshSectionVisible(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	bool bVisible = false;
	if (!Params->TryGetBoolField(TEXT("visible"), bVisible))
	{
		return mcp_common::MakeErrorReply(TEXT("visible (bool) is required"));
	}
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);
	int32 SectionIndex = 0;
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_ReadSectionIndex(Params, SectionIndex)) { return BadIndex; }

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }
	// SetMeshSectionVisible silently no-ops on out-of-range indices; validate up-front
	// so the caller gets an honest error instead of a false success.
	if (SectionIndex < 0 || SectionIndex >= PMC->GetNumSections())
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Section index %d out of range (num_sections=%d) on actor '%s'"),
				SectionIndex, PMC->GetNumSections(), *ActorLabel));
	}

	PMC->SetMeshSectionVisible(SectionIndex, bVisible);
	const bool bReadVisible = PMC->IsMeshSectionVisible(SectionIndex);
	const bool bApplied = bReadVisible == bVisible;

	TSharedPtr<FJsonObject> Data = ProceduralMesh_NewSectionData(ActorLabel, SectionIndex);
	Data->SetBoolField(TEXT("visible"), bReadVisible);
	Data->SetNumberField(TEXT("total_sections"), PMC->GetNumSections());
	return mcp_common::MakeOutcomeReply(Data, bApplied, bApplied ? FString() : FString::Printf(
		TEXT("set_procedural_mesh_section_visible: section %d on actor '%s' reads visible=%s after asking for %s"),
		SectionIndex, *ActorLabel, bReadVisible ? TEXT("true") : TEXT("false"), bVisible ? TEXT("true") : TEXT("false")));
}

// MCP:get_procedural_mesh_section_data - Read back the raw geometry (vertices, triangles, normals, UV0, tangents, colors) of a single procedural mesh section. A negative or missing section is an error.
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param section_index - Required target section index (>= 0)
//   @returns { actor_label, section_index, vertex_count, triangle_count, vertices, triangles, normals, uv0, tangents, colors, local_box, collision_enabled, visible }

TSharedPtr<FJsonObject> HandleGetProceduralMeshSectionData(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);
	int32 SectionIndex = 0;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredNumber(Params, TEXT("section_index"), SectionIndex)) { return Missing; }
	if (TSharedPtr<FJsonObject> BadIndex = ProceduralMesh_CheckSectionIndex(SectionIndex)) { return BadIndex; }

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }
	const FProcMeshSection* Section = PMC->GetProcMeshSection(SectionIndex);
	if (!Section)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Section %d does not exist on actor '%s'"),
				SectionIndex, *ActorLabel));
	}

	auto Vec3 = [](const FVector& V)
	{
		TArray<TSharedPtr<FJsonValue>> A = mcp_common::VectorToJsonArray(V);
		return A;
	};

	TArray<TSharedPtr<FJsonValue>> Vertices, Normals, UV0, Tangents, Colors;
	for (const FProcMeshVertex& V : Section->ProcVertexBuffer)
	{
		Vertices.Add(MakeShared<FJsonValueArray>(Vec3(V.Position)));
		Normals.Add(MakeShared<FJsonValueArray>(Vec3(V.Normal)));

		UV0.Add(MakeShared<FJsonValueArray>(mcp_common::Vector2DToJsonArray(V.UV0)));

		// FProcMeshTangent is { FVector TangentX; bool bFlipTangentY } — not a plain vector.
		TArray<TSharedPtr<FJsonValue>> Tan = Vec3(V.Tangent.TangentX);
		Tan.Add(MakeShared<FJsonValueBoolean>(V.Tangent.bFlipTangentY));
		Tangents.Add(MakeShared<FJsonValueArray>(Tan));

		// FColor is 0-255 bytes (not FLinearColor).
		TArray<TSharedPtr<FJsonValue>> Col = mcp_common::ColorToJsonArray(V.Color);
		Colors.Add(MakeShared<FJsonValueArray>(Col));
	}

	TArray<TSharedPtr<FJsonValue>> Triangles;
	for (uint32 Index : Section->ProcIndexBuffer)
	{
		Triangles.Add(MakeShared<FJsonValueNumber>(static_cast<double>(Index)));
	}

	TSharedPtr<FJsonObject> Box = MakeShared<FJsonObject>();
	Box->SetArrayField(TEXT("min"), Vec3(Section->SectionLocalBox.Min));
	Box->SetArrayField(TEXT("max"), Vec3(Section->SectionLocalBox.Max));

	TSharedPtr<FJsonObject> Data = ProceduralMesh_NewSectionData(ActorLabel, SectionIndex);
	Data->SetNumberField(TEXT("vertex_count"), Section->ProcVertexBuffer.Num());
	Data->SetNumberField(TEXT("triangle_count"), Section->ProcIndexBuffer.Num() / 3);
	Data->SetArrayField(TEXT("vertices"), Vertices);
	Data->SetArrayField(TEXT("triangles"), Triangles);
	Data->SetArrayField(TEXT("normals"), Normals);
	Data->SetArrayField(TEXT("uv0"), UV0);
	Data->SetArrayField(TEXT("tangents"), Tangents);
	Data->SetArrayField(TEXT("colors"), Colors);
	Data->SetObjectField(TEXT("local_box"), Box);
	Data->SetBoolField(TEXT("collision_enabled"), Section->bEnableCollision);
	Data->SetBoolField(TEXT("visible"), Section->bSectionVisible);
	return mcp_common::MakeOkReply(Data);
}

// MCP:slice_procedural_mesh - Slice a procedural mesh in place with a plane, optionally spawning the other half as a new PMC on the same actor. NOT idempotent: mutates the mesh destructively; re-running slices the already-sliced result. The result is read back against the plane the engine cuts with (in component space): sliced is true when every vertex left lies on the kept side or on the plane, and every vertex of the other half on the far side or on it; the call fails otherwise (misplaced_vertex_count). A plane that misses the mesh leaves it as it was, which is still sliced true.
//   @param actor_label - Editor label of the actor carrying the PMC
//   @param component_index - Optional 0-based PMC index on the actor; defaults to 0
//   @param plane_position - [x,y,z] world-space point on the slice plane
//   @param plane_normal - [x,y,z] slice plane normal (must be non-zero); geometry on the positive side is kept
//   @param create_other_half - Optional bool; if true, the sliced-off half is spawned as a new PMC on the same actor
//   @param cap_option - Optional "NoCap" | "CreateNewSectionForCap" | "UseLastSectionForCap"; defaults to "NoCap"
//   @param cap_material_path - Optional /Game path to a UMaterialInterface for the cap
//   @returns { actor_label, sliced, misplaced_vertex_count, total_sections, other_half_created, other_half_component_name?, other_half_sections? }

TSharedPtr<FJsonObject> HandleSliceProceduralMesh(
	const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	int32 ComponentIndex = 0;
	Params->TryGetNumberField(TEXT("component_index"), ComponentIndex);

	FVector PlanePosition = FVector::ZeroVector;
	FVector PlaneNormal = FVector::ZeroVector;
	const TArray<TSharedPtr<FJsonValue>>* PosArr = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* NormArr = nullptr;
	if (Params->TryGetArrayField(TEXT("plane_position"), PosArr) && PosArr && PosArr->Num() == 3)
	{
		PlanePosition.Set((*PosArr)[0]->AsNumber(), (*PosArr)[1]->AsNumber(), (*PosArr)[2]->AsNumber());
	}
	if (Params->TryGetArrayField(TEXT("plane_normal"), NormArr) && NormArr && NormArr->Num() == 3)
	{
		PlaneNormal.Set((*NormArr)[0]->AsNumber(), (*NormArr)[1]->AsNumber(), (*NormArr)[2]->AsNumber());
	}
	if (PlaneNormal.IsNearlyZero())
	{
		return mcp_common::MakeErrorReply(TEXT("plane_normal must be a non-zero [x,y,z] vector"));
	}

	EProcMeshSliceCapOption CapOption = EProcMeshSliceCapOption::NoCap;
	FString CapOptionStr;
	if (Params->TryGetStringField(TEXT("cap_option"), CapOptionStr))
	{
		if (CapOptionStr == TEXT("CreateNewSectionForCap")) { CapOption = EProcMeshSliceCapOption::CreateNewSectionForCap; }
		else if (CapOptionStr == TEXT("UseLastSectionForCap")) { CapOption = EProcMeshSliceCapOption::UseLastSectionForCap; }
		else if (CapOptionStr == TEXT("NoCap")) { CapOption = EProcMeshSliceCapOption::NoCap; }
		else
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Invalid cap_option '%s' (expected NoCap|CreateNewSectionForCap|UseLastSectionForCap)"),
					*CapOptionStr));
		}
	}

	bool bCreateOtherHalf = false;
	Params->TryGetBoolField(TEXT("create_other_half"), bCreateOtherHalf);

	TSharedPtr<FJsonObject> Err;
	UProceduralMeshComponent* PMC = ProceduralMesh_FindComponent(ActorLabel, ComponentIndex, Err);
	if (!PMC) { return Err; }

	UMaterialInterface* CapMaterial = nullptr;
	FString CapMaterialPath;
	if (Params->TryGetStringField(TEXT("cap_material_path"), CapMaterialPath) && !CapMaterialPath.IsEmpty())
	{
		CapMaterial = LoadObject<UMaterialInterface>(nullptr, *CapMaterialPath);
		if (!CapMaterial)
		{
			return mcp_common::MakeErrorReply(
				FString::Printf(TEXT("Failed to load cap material: %s"), *CapMaterialPath));
		}
	}

	// The plane SliceProceduralMesh cuts with, in the component's space: the world plane through the inverse component
	// transform, its normal transformed without scale and normalized.
	const FTransform ComponentToWorld = PMC->GetComponentTransform();
	const FPlane LocalPlane(ComponentToWorld.InverseTransformPosition(PlanePosition),
		ComponentToWorld.InverseTransformVectorNoScale(PlaneNormal).GetSafeNormal());

	UProceduralMeshComponent* OtherHalf = nullptr;
	UKismetProceduralMeshLibrary::SliceProceduralMesh(PMC, PlanePosition, PlaneNormal,
		bCreateOtherHalf, OtherHalf, CapOption, CapMaterial);

	// Read back: the vertices of every section with triangles lie on the side of the plane Side says (+1 kept, -1 the
	// other half), or on it within float precision (the cut and cap vertices). Sections without triangles are skipped,
	// as the engine skips them.
	auto CountMisplaced = [&LocalPlane](UProceduralMeshComponent* Mesh, double Side)
	{
		int32 Count = 0;
		for (int32 Index = 0; Index < Mesh->GetNumSections(); ++Index)
		{
			const FProcMeshSection* Section = Mesh->GetProcMeshSection(Index);
			if (Section == nullptr || Section->ProcIndexBuffer.Num() == 0)
			{
				continue;
			}
			for (const FProcMeshVertex& Vertex : Section->ProcVertexBuffer)
			{
				const double Tolerance = 1e-2 + 1e-5 * Vertex.Position.GetAbsMax();
				Count += (Side * LocalPlane.PlaneDot(Vertex.Position) < -Tolerance) ? 1 : 0;
			}
		}
		return Count;
	};
	const int32 Misplaced = CountMisplaced(PMC, 1.0) + (OtherHalf != nullptr ? CountMisplaced(OtherHalf, -1.0) : 0);
	const bool bSliced = Misplaced == 0;

	TSharedPtr<FJsonObject> Data = MakeShared<FJsonObject>();
	Data->SetStringField(TEXT("actor_label"), ActorLabel);
	Data->SetBoolField(TEXT("sliced"), bSliced);
	Data->SetNumberField(TEXT("misplaced_vertex_count"), Misplaced);
	Data->SetNumberField(TEXT("total_sections"), PMC->GetNumSections());
	Data->SetBoolField(TEXT("other_half_created"), OtherHalf != nullptr);
	if (OtherHalf)
	{
		Data->SetStringField(TEXT("other_half_component_name"), OtherHalf->GetName());
		Data->SetNumberField(TEXT("other_half_sections"), OtherHalf->GetNumSections());
	}
	return mcp_common::MakeOutcomeReply(Data, bSliced, bSliced ? FString() : FString::Printf(
		TEXT("slice_procedural_mesh: %d vertices of actor '%s' read back on the wrong side of the slice plane after the slice"),
		Misplaced, *ActorLabel));
}

// ---------------------------------------------------------------------------
// Typed component removal + material assignment.
// ---------------------------------------------------------------------------

// MCP:remove_procedural_mesh_component - Destroy the UProceduralMeshComponent on a named actor in the editor world (inverse of create_procedural_mesh_component). It removes only the FIRST such component it finds, so an actor carrying several needs one call each; the response says whether one was found at all, and whether it was the actor's root. An actor without one succeeds with removed false and a note. removed is read back from the actor after DestroyComponent (off its component list and being destroyed), and the call fails when it is false.
//   @param actor_label - Editor label of the actor carrying the component
//   @returns { actor_name, removed, component_name?, was_root?, note? }

TSharedPtr<FJsonObject> HandleRemoveProceduralMeshComponent(const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	UWorld* World = nullptr;
	if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(World)) { return NoWorld; }
	AActor* Actor = mcp_common::FindActorByName(World, ActorLabel);
	if (!Actor)
	{
		return mcp_common::MakeErrorReply(
			FString::Printf(TEXT("Actor not found: %s"), *ActorLabel));
	}
	UProceduralMeshComponent* PMC = Actor->FindComponentByClass<UProceduralMeshComponent>();
	TSharedPtr<FJsonObject> Resp = MakeShared<FJsonObject>();
	Resp->SetStringField(TEXT("actor_name"), Actor->GetName());
	bool bRemoved = false;
	if (PMC)
	{
		const bool bWasRoot = (Actor->GetRootComponent() == PMC);
		Resp->SetStringField(TEXT("component_name"), PMC->GetName());
		Resp->SetBoolField(TEXT("was_root"), bWasRoot);
		// DestroyComponent returns void, so the outcome is read back from the actor: the component must be off its
		// component list and marked for destruction.
		PMC->DestroyComponent();
		const TInlineComponentArray<UProceduralMeshComponent*> Remaining(Actor);
		bRemoved = !Remaining.Contains(PMC) && PMC->IsBeingDestroyed();
		if (bRemoved && bWasRoot)
		{
			Resp->SetStringField(TEXT("note"),
				TEXT("Component was the actor's root; the actor is left without a transform until another root is assigned"));
		}
	}
	else
	{
		Resp->SetStringField(TEXT("note"), TEXT("Actor has no UProceduralMeshComponent"));
	}
	Resp->SetBoolField(TEXT("removed"), bRemoved);
	// The actor read with no component to remove already is as requested; one that had it must have lost it.
	const bool bGone = PMC == nullptr || bRemoved;
	return mcp_common::MakeOutcomeReply(Resp, bGone, bGone ? FString()
		: mcp_common::MeasuredOutcomeError(TEXT("remove_procedural_mesh_component"), TEXT("removed")));
}

// MCP:set_procedural_mesh_material - Assign a material to one slot of the first UProceduralMeshComponent on an editor-world actor (found by label or object name) with SetMaterial, marking the actor package dirty without saving. Returns the loaded material_path, element_index and previous_material_path when the slot had a material. element_index may name a slot the component has (one per section, or an existing override) or the next one past them; a negative one, or one further past, is an error checked before anything changes. A slot that already holds the material succeeds with material_set false and a note, touching nothing; otherwise material_set is read back from the slot and the call fails when it is false.
//   @param actor_label - Editor label or object name of the actor; the first actor matching either is used
//   @param material_path - Material or material instance asset path, e.g. "/Game/Materials/M_Rock"
//   @param element_index - Material slot index, usually the section index; default 0; from 0 up to the larger of the section count and the override count
//   @returns { actor_label, material_path, element_index, material_set, previous_material_path?, note?, changed?: bool }

TSharedPtr<FJsonObject> HandleSetProceduralMeshMaterial(const TSharedPtr<FJsonObject>& Params)
{
	FString ActorLabel;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("actor_label"), ActorLabel)) { return Missing; }
	FString MaterialPath;
	if (TSharedPtr<FJsonObject> Missing = mcp_common::ReadRequiredString(Params, TEXT("material_path"), MaterialPath)) { return Missing; }
	// Read as a double so a number outside int32 is refused below instead of failing the int32 read and naming slot 0.
	double ElementIndexD = 0.0;
	Params->TryGetNumberField(TEXT("element_index"), ElementIndexD);

	UWorld* EditorWorld = nullptr;
	if (TSharedPtr<FJsonObject> NoWorld = mcp_common::RequireEditorWorld(EditorWorld)) { return NoWorld; }

	AActor* Owner = mcp_common::FindActorByName(EditorWorld, ActorLabel);
	if (Owner == nullptr)
	{
		return mcp_common::MakeErrorReply(FString::Printf(TEXT("Actor not found: %s"), *ActorLabel));
	}
	UProceduralMeshComponent* MeshComponent = Owner->FindComponentByClass<UProceduralMeshComponent>();
	if (MeshComponent == nullptr)
	{
		return mcp_common::MakeErrorReply(FString::Printf(TEXT("Actor '%s' has no UProceduralMeshComponent"), *ActorLabel));
	}

	// SetMaterial ignores a negative slot and grows the override list up to any other, so a far index allocates that
	// many slots (2147483647 overflows the count and crashes). A slot may name one the component has (a section's or
	// an override's) or the next one past them.
	const int32 NumSections = MeshComponent->GetNumMaterials();
	const int32 NumOverrides = MeshComponent->GetNumOverrideMaterials();
	const int32 MaxElementIndex = FMath::Max(NumSections, NumOverrides);
	if (ElementIndexD < 0.0 || ElementIndexD > MaxElementIndex)
	{
		return mcp_common::MakeErrorReply(FString::Printf(
			TEXT("element_index must be between 0 and %d (got %g): actor '%s' has %d sections and %d material overrides, and a slot may be at most one past them; nothing was changed"),
			MaxElementIndex, ElementIndexD, *ActorLabel, NumSections, NumOverrides));
	}
	const int32 ElementIndex = static_cast<int32>(ElementIndexD);

	UMaterialInterface* NewMaterial = LoadObject<UMaterialInterface>(nullptr, *MaterialPath);
	if (NewMaterial == nullptr)
	{
		return mcp_common::MakeErrorReply(FString::Printf(TEXT("Could not load UMaterialInterface at %s"), *MaterialPath));
	}

	TSharedPtr<FJsonObject> Resp = MakeShared<FJsonObject>();
	Resp->SetStringField(TEXT("actor_label"), Owner->GetActorLabel());
	Resp->SetStringField(TEXT("material_path"), NewMaterial->GetPathName());
	Resp->SetNumberField(TEXT("element_index"), ElementIndex);

	// Remember what the slot held before assigning. A slot that already holds this material is left alone: the
	// engine would change nothing, so neither the component nor its package is touched.
	const UMaterialInterface* Previous = MeshComponent->GetMaterial(ElementIndex);
	const FString PreviousPath = Previous ? Previous->GetPathName() : FString();
	if (!PreviousPath.IsEmpty())
	{
		Resp->SetStringField(TEXT("previous_material_path"), PreviousPath);
	}
	if (Previous == NewMaterial)
	{
		Resp->SetBoolField(TEXT("material_set"), false);
		Resp->SetStringField(TEXT("note"), FString::Printf(
			TEXT("Slot %d already has this material; nothing was changed"), ElementIndex));
		return mcp_common::MakeNoChangeReply(Resp, TEXT("UProceduralMeshComponent::GetMaterial of the slot is the material"));
	}

	// Modify first, then dirty the owning package; material_set is read back from the slot.
	MeshComponent->Modify();
	MeshComponent->SetMaterial(ElementIndex, NewMaterial);
	Owner->MarkPackageDirty();
	const bool bMaterialSet = MeshComponent->GetMaterial(ElementIndex) == NewMaterial;

	Resp->SetBoolField(TEXT("material_set"), bMaterialSet);
	return mcp_common::MakeOutcomeReply(Resp, bMaterialSet, bMaterialSet ? FString()
		: mcp_common::MeasuredOutcomeError(TEXT("set_procedural_mesh_material"), TEXT("material_set")));
}

const McpCommandFamilies::FRegistrar Registration =
{
	{ TEXT("clear_procedural_mesh"), &HandleClearProceduralMesh },
	{ TEXT("create_procedural_box_mesh"), &HandleCreateProceduralBoxMesh },
	{ TEXT("create_procedural_grid_mesh"), &HandleCreateProceduralGridMesh },
	{ TEXT("create_procedural_mesh_component"), &HandleCreateProceduralMeshComponent },
	{ TEXT("get_procedural_mesh_info"), &HandleGetProceduralMeshInfo },
	{ TEXT("get_procedural_mesh_section_data"), &HandleGetProceduralMeshSectionData },
	{ TEXT("remove_procedural_mesh_component"), &HandleRemoveProceduralMeshComponent },
	{ TEXT("set_procedural_mesh_material"), &HandleSetProceduralMeshMaterial },
	{ TEXT("set_procedural_mesh_section_visible"), &HandleSetProceduralMeshSectionVisible },
	{ TEXT("slice_procedural_mesh"), &HandleSliceProceduralMesh },
	{ TEXT("set_procedural_mesh_section_vertices"), &HandleUpdateProceduralMeshSection },
};
} // namespace UEAgentProceduralMeshCommands
