# Changelog

Notable changes to UEAgent, newest first. Versions follow [Semantic Versioning](https://semver.org).

## Unreleased

No mutating tool answers a constant `success: true` any more: the remaining 194 on the outcome-honesty baseline now
take it from a re-read, an engine return value or a counter, or declare what they cannot observe. The gate now also
covers the tools named after an ambiguous verb (`run_`, `play_`, `stop_`, `undo`, `execute_`...), and tracks two more
debts: a bare success on one path of a tool that measures on another, and a "done" field written as a literal `true`.
After a second pass over about 500 tools the 38 ambiguous-verb tools with a constant success measure it, and a third
pass over the remaining 292 clears both new debts (312 and 246 at the start) to zero: every no-op names the read that
found the state already as requested, and every "done" field is the bool its check produced. The tools that declare
an effect unverifiable went from 78 to 25 among the mutating tools and from 20 to 12 among the ambiguous ones: the
rest now read an engine getter. All four baseline lists are empty, so a new tool carrying any debt fails CI.

### Added

- **Outcome gate over four debts.** `Tools/audit_outcome_honesty.py --check` audits the mutating and the
  ambiguous-verb tools and fails when a tool newly carries any of `hardcoded_success`, `no_outcome_signal`,
  `mixed_success_paths` or `literal_true_claims` (`Tools/outcome_honesty_baseline.json` lists each). It follows a
  handler into an optional module's backend interface (the game feature tools), accepts a definition with
  `const`/`override` after its parameters, and no longer counts a reply built with `MakeErrorReply` as a success.
- **`mcp_common::MakeNoChangeReply`** for a write that finds its target already as requested: it names the read
  that found the state, sets `changed` false and records that read as verified evidence, where such paths answered
  a bare success the audit could not tell from an unchecked claim.

### Changed

- **Second pass: success comes from what was read back.** Animation Blueprints, montages, sequences, curves, notifies
  and pose assets; pose search, skeletons and skeletal meshes; assets and collections; audio, submixes, modulation,
  MetaSound, subtitles and sound cues; Blueprints, editor utilities, cameras, curve tables, collision settings;
  Landscape, game features, actor state, behavior trees, blackboards and Chooser tables; Control Rig, IK Rig, Mass,
  Smart Objects, StateTree, GAS, the dedicated server; data assets and tables, data registries, string tables, data
  layers, transactions and undo, automation, plugins, Niagara; water, Geometry Script, HLOD, lights, textures and
  render targets, delegate subscriptions, Enhanced Input, Interchange, play-in-editor and level instances; PCG,
  World Partition, streaming, materials and Substrate, media, Movie Render Queue and Sequencer; timelines,
  procedural meshes and UVs, navigation, EQS, packaging, traces, Chaos and physics assets; physics authoring, source
  control, MVVM and Common UI, widgets and USD. Each reads the effect back and fails, with what it read, when it
  did not land; a no-op reads the state first and says so.
- **Third pass: no bare success and no literal "done" left.** Read-backed no-ops (already present, already absent,
  already set) answer `MakeNoChangeReply` across animation authoring and Animation Blueprints, StateTree, behavior
  trees, Smart Objects, Niagara, MetaSound, Sequencer, Chooser, IK Rig, pose search, physics assets, PCG, cameras,
  widgets, USD, curve and string tables, data assets and registries, materials, audio and more; the file-local
  no-change helpers forward to it. Fields such as `applied`, `changed`, `created`, `added`, `removed`, `set` and
  `connected` carry the read-back. `execute_python`, `execute_python_file`, `set_control_bus_value` and
  `compile_material` declare their effect `not_verifiable`; the dry runs of `consolidate_assets`, `rename_assets`,
  `reparent_blueprint` and `set_named_slot_content` report `not_attempted`.
- **Third pass: calls that now fail where they reported success.** The Sequencer section and key setters, the Niagara
  emitter, renderer, stage and data-interface setters, `set_component_property`, `set_blueprint_variable_default`
  (new `stored`), `attach_actor` (new `attach_parent`), `remove_field_node`, `remove_geometry_collection_source` and
  `set_data_table_rows_from_json` when what they wrote does not read back; the create tools for world partition maps,
  string tables, material instances and functions, widget Blueprints, sound cues, soundfield submixes, physics assets,
  PCG graphs and landscape grass types when the new asset does not load back; IK Rig writes the engine refused
  (`create_ik_rig` mesh, out-of-range `set_ik_solver_enabled`, fully refused bone or chain values, an unmapped
  `set_retargeter_chain_mapping` target, an unknown `rename_ik_retarget_chain` chain), and
  `set_retargeter_op_settings` given nothing to set; `rename_curve_table_row` without `row_name` or onto a taken name;
  `remove_metasound_graph_input`/`output` when the names cannot be read.
- **Calls that now fail where they reported success.** `execute_batch` when any item fails; `compile_anim_blueprint`
  on compile errors; `create_locomotion_anim_blueprint` when a state or transition is missing (`not_built`);
  `start_package_build` and `start_source_control_submit` while one is running, and `launch_dedicated_server`
  while a server runs; `set_recast_navmesh_settings` without a RecastNavMesh; `activate_ability` and
  `trigger_behavior_on_actor` when refused; `stop_sound` when the sound still plays; `pause_play_in_editor` and
  `resume_play_in_editor` without a session; `possess_pawn` when the pawn is not possessed afterwards;
  `play_widget_animation` without a live widget; `render_widget_preview` when headless or no file was written;
  `focus_viewport` with no viewport; `build_lighting` when the build call fails; `undo`/`redo` when fewer steps
  were undone than asked; `move_actors_to_level` on a partial move; `run_external_project_script` on a non-zero
  exit; `execute_console_command` when nothing handled the command; `set_plugin_enabled` when the project file
  does not read back the state; `set_data_layer_runtime_state` outside PIE; `set_light_properties` when the engine
  clamps a value; the collision channel and profile tools when `DefaultEngine.ini` is not written;
  `set_metasound_node_property` when the stored field does not match (a struct given in another JSON shape than
  the converter writes can fail although it landed). Asynchronous work (game feature transitions, PCG generation,
  package builds, trace stop, render cancel, server stop) succeeds as started and reports `not_verifiable` until it
  can be read.
- **`set_ai_sight_radius`** asks the perception system to re-read the listener's senses
  (`RequestStimuliListenerUpdate`) after writing the radii.
- **`call_function`** no longer writes `data.success`; without `transact` its effect is reported `not_verifiable`.

- **The last hardcoded successes read back what they changed.** GAS authoring and gameplay tags, gameplay runtime
  (abilities, attributes, Mass, Smart Objects, AI, game mode), decals, reflection and scene captures, lights,
  sky/fog/cloud/post-process, cameras and widgets, physics, PCG, runtime virtual textures, replication, HLOD,
  Geometry Script and procedural meshes, navigation and EQS, StateTree, triggers, water, imports, collections,
  render jobs, Interchange and the Blueprint debugger tools. A value the engine clamps or ignores, an asset that does
  not load back, a save that fails or an effect that did not land now fails the call, with what was read in the
  payload (`mismatched_fields`, `not_applied`, `saved`/`save_error` and similar).
- **Effects with no getter say so.** The gameplay debugger's category list, a sky light recapture, the reflection
  capture cubemaps and a runtime virtual texture volume's fitted transform are reported as `not_verifiable`.
- **`set_state_tree_component_parameter_override` with `clear_overrides`** clears every override flag the re-bind
  leaves set, instead of relying on the re-bind to drop them.
- **`unassign_runtime_virtual_texture_from_landscape`** also clears the slot on the landscape's streaming proxies,
  which `assign_runtime_virtual_texture_to_landscape` writes.
- **`rebuild_reflection_captures`** fails where nothing can render (`-nullrhi`) and there are captures to redo.
- **The generated `set_sky_atmosphere_properties`, `set_exponential_height_fog_properties`,
  `set_volumetric_cloud_properties` and `set_sky_light_properties`** compare each supplied field with the component
  (`Tools/codegen_property_handlers.py`).

### Fixed

- **`create_runtime_virtual_texture`** writes the material type: it was looked up as a byte property, which an
  `enum class` UPROPERTY is not, so the requested type was never set.
- **`clear_usd_payloads`** answered success, with no error, whenever USD logged a message; an unresolved prim fails.
- **`restore_actor_state`** compares a restored property with the converter that wrote it, so a gameplay tag
  container is not reported as mismatched.
- **`register_smart_object_actor`** accepts a component that reads back a parameterized variation of the definition.
- **`register_gameplay_tag_event`** decides on this listener's handle; it used to accept any bound listener.
- **`add_widget_property_binding`** with `save=false` validates against the skeleton class, which already holds a
  function added since the last compile.
- **`set_light_properties`** expects the engine's clamp of `barn_door_angle` and `barn_door_length` (the setter's
  result on a transient component) and notes the clamp, where an out-of-range request failed a correct write.
- **Reply shape:** `compile_material`, `set_component_property`, `set_static_mesh_properties` and `attach_actor` now
  answer the standard envelope, with their fields under `data` (they returned a flat object before).
- **`create_anim_blueprint`** fails when the Blueprint already exists for another skeleton than the `skeleton_path`
  given; **`rename_niagara_emitter_handle`** reports a failed check, not a verified no-op, when the engine keeps a name
  that differs from `new_name` in its trailing number; **`set_keyframe_interpolation`** reads the key back through a
  fresh lookup; **`delete_chooser_table`**, **`create_widget_blueprint`** and **`create_sound_cue`** read existence
  without `DoesAssetExist`, which answers false during Play-in-Editor.
- **`spawn_actor`** refuses a `static_mesh` that loads nothing before spawning, where it left a meshless actor behind
  a failed call; **`end_transaction`** and **`cancel_transaction`** no longer fail when the agent's transaction was
  opened inside one already open (new `outer_transaction` note); StateTree node property setters read back through
  the shared `PropertyHoldsJson`; **`remove_widget_property_binding`** matches a binding by widget and property, as
  `add_widget_property_binding` does.
- **`run_smoke_tests`** reports the engine's silent skip on cooked-data platforms, during Play-in-Editor, in program
  builds and in commandlets as not run, where it answered `all_passed` true with nothing run.
- **`set_metasound_node_property`** accepts an enum field given as its integer: the read-back holds the entry name.
- **`set_component_property`** and **`restore_actor_state`** compare through one shared `mcp_common::PropertyHoldsJson`
  with deep comparison, and a subobject given as a JSON object is compared field by field against the one held, so a
  correct write no longer fails because each conversion builds a new subobject.
- **`add_bus_to_mix`** answers `added` false for a bus already in the mix; **`remove_geometry_collection_source`** no
  longer dirties the asset or leaves an undo step when the source is already absent;
  **`create_locomotion_anim_blueprint`** answers an error, not null, when a step gives no reply;
  **`bind_widget_to_viewmodel`** on a Blueprint without MVVM support carries its error message.
- **`duplicate_actor`** accepts a copy placed in its source's level (a sublevel) as well as the current one.
- **`add_blueprint_function`** reports, for an event override that already exists on another ubergraph page or in a collapsed graph, the graph that holds it, so the read-back no longer fails on it; `interchange_reset_actors` names its verification enum with its namespace (a compile error).
- **`Tools/smoke_test.py`** expects the calls that now fail on purpose (`add_impulse_to_actor` in the editor world,
  `execute_batch` with a refused item, `pause_play_in_editor` without PIE) and reads their data under `result`.
- **`Tools/audit_outcome_honesty.py`** no longer reads a builder lambda's own payload of the same name
  (`return Data;` inside the lambda) as the handler returning its payload raw.
- **`Tools/audit_outcome_honesty.py`** counts a flat reply's guarded `success = false` that falls through to its one
  return as a measured outcome, and audits a tool whose catalog entry declares `readOnlyHint` as read-only whatever
  its verb (`select_mesh_triangles`, `create_asset_documentation`, `create_project_overview`).
- **`add_gameplay_tag_redirect`** no longer claims a `RefreshTagRedirects` call the code never made, nor that the
  redirect is live in the editor at once: `needs_restart` is true whenever the call added a pair, in the editor too.
  `remove_gameplay_tag_redirect` says the same of a removal.
- **The `set_attribute_meta_on_set_class` description** says that its validation call writes the AttributeSet
  CDO's values in memory for the session; it claimed the CDO was never written.

## 2.13.0 - 2026-11-27

About 230 tools now take their `success` from a re-read of what they changed, where it used to be a constant. A
failed call is marked as an MCP tool error. 42 list and find tools return their results a page at a time. The
catalog gives more parameters a type, an enum or a default.

### Added

- **Paging for 42 `list_` and `find_` tools.** They take `offset` and `limit` (100 by default, 1000 at most) and
  answer `total`, `returned`, `truncated` and `next_offset`.
- **CI gate on outcome honesty.** `Tools/audit_outcome_honesty.py --check` compares the mutating tools whose
  `success: true` is a constant against `Tools/outcome_honesty_baseline.json`. It fails when a new tool joins that
  list or the count rises. `--write-baseline` updates the file after tools are fixed.
- **Richer parameter schemas.** Compared with 2.12.0:

  | In the catalog | 2.12.0 | 2.13.0 |
  |---|---|---|
  | Parameters with an `enum` | 18 | 90 |
  | Structured `default`s | 0 | 622 |
  | `integer` parameters | 38 | 460 |
  | Arrays without `items` | 318 | 0 |
  | `any` parameters | 50 | 28 |
  | Parameters with no description | 8 | 0 |

  Unions are published as `anyOf`. The server reads `enum`, `items` and `default` from the catalog. The catalog
  generator fails on an array without `items` or on an invalid default.

### Changed

- **A failed call is an MCP tool error.** `tools/call` returns `isError: true` for any `success: false`, not only for
  refusals. A client that reads only `isError` no longer takes a failure for a success.
- **A handler payload with no `success` field succeeds only if it has no `error`.** A non-empty `error` with no
  `success` makes the call fail, and so does a null payload. When a failure has no message of its own, the call
  answers `Command reported a failure (see result for details)`.
- **About 230 tools check their result before reporting success.** The audit's count of mutating tools whose
  `success: true` is a constant falls from 425 to 194. The tools covered are in these domains:
  - Editor and Level
  - Blueprint
  - Animation, SkeletalMesh and StaticMesh
  - USD and Material
  - BehaviorTree and AIPerception
  - Niagara and GAS
  - Audio Modulation and GameFeatures

  These tools now fail when the re-read does not match. In particular:
  - `compile_blueprint` fails when the compile has errors. The compiler's payload is included in the answer.
  - `add_graph_node` with `compile=true` lists the errors in `compile_errors` without failing the call.
  - `fixup_redirectors` fails when only some redirectors are fixed.
  - `import_font_file` fails when no `UFont` was saved.
  - `set_streaming_level_loaded` and `set_streaming_level_visible` fail when the level does not reach the state
    they asked for.
  - `set_actor_label` fails when the editor rejects the label.
  - `set_landscape_spline_control_point` is an error when no field to change is given.
  - The AnimGraph tools fail when the save fails.
  - `set_usd_variant_selection` fails when a stronger layer overrides the selection.
  - `add_usd_reference` and `add_usd_payload` fail when USD rejects the arc.
  - `disconnect_material_expressions` is an error on an unknown pin.
  - `set_material_physical_material` fails when the save fails.
  - `compile_material` says that it cannot verify the result (`NotVerifiable`), because the compile is
    asynchronous.
  - `spawn_niagara_component` checks the system and the label of the component it spawned.
  - `set_blackboard_value` re-reads the value. A path it cannot resolve is an error.
- **Lists that had no limit now return 100 entries by default.** Pass `limit` (up to 1000) and follow
  `next_offset` to read the rest. `count` is the number of entries in the page.
  - `list_mass_archetypes` still answers `total` as the number of live entities.
  - `find_unused_assets` returns the `deletion_candidates` of the page and the overall
    `deletion_candidate_count`.
- **13 tool descriptions over 1500 characters were shortened.** For example, `add_graph_node`'s went from 2516 to
  1460 characters.

### Fixed

- `add_ai_stimuli_source` did nothing in the editor. It now saves `RegisterAsSourceForSenses`. An unknown sense is an
  error, where it used to fall back to Sight.
- The dispatch no longer has a `try`/`catch` around it. The plugin builds without C++ exceptions, so the `catch`
  could never run.

## 2.12.0 - 2026-11-19

New tools read and drive the Content Browser and the asset editors, query the navmesh, draw debug shapes, wait for
asset compilation and audit textures, meshes, asset names and level actors.

### Added

- **Content Browser and asset editor tools** (domain `Editor`): `get_selected_assets` and `get_content_browser_path`
  read what the Content Browser shows, `sync_content_browser_to_assets` points it at assets, and
  `open_asset_editor`, `close_asset_editor` and `list_open_asset_editors` open, close and list the asset editors.
- **`list_plugins`** lists the plugins the editor discovered, with whether each is enabled and mounted, its type,
  version, category and path, and filters on them.
- **`get_asset_compilation_status` and `wait_for_asset_compilation`** read and wait on the editor's asynchronous
  compilation (shaders, textures, meshes, sounds...), so a capture or a readback does not catch it half done.
- **`draw_debug_shapes` and `clear_debug_shapes`** draw lines, arrows, boxes, spheres, points and text into the
  editor world or a Play-in-Editor world, for a duration or until cleared, to show a location, a bound or a path.
- **Navmesh queries** (domain `Navigation`): `find_nav_path` finds a path between two points,
  `project_point_to_navmesh` projects a point onto the navmesh, and `get_random_reachable_point` picks a point
  reachable from another.
- **Audits** (domain `Audit`): `audit_textures`, `audit_static_meshes`, `audit_asset_naming` and
  `audit_level_actors` answer findings, each with a severity and a suggested fix, a page at a time.
- `list_pie_widgets` takes `include_bindings`: it lists, on each widget, the bindings its Widget Blueprint compiled
  and whether the target's delegate is bound. The parameter was accepted and ignored.
- `set_anim_transition_rule_from_bool` takes `negate`: with `true` the transition passes while the bool is false.

### Changed

- `set_landscape_height_in_box` requires `delta_z`. A call without it succeeded and changed nothing.
- `get_plugin_status` answers the `.uplugin` file's creation time in `plugin_created_date`, where it answered the
  descriptor's URL; the URL moves to `plugin_created_by_url`.

### Fixed

- `flatten_landscape_in_box` without a target height flattens to the 32768 midpoint, as documented, not to 0.
- `reorder_niagara_modules`, the modulation generator (LFO) write, the collision channel and profile tools,
  `rename_widget`, `duplicate_widget` and `reparent_widget` answer an error where they asserted and stopped the
  editor.
- A Windows clone passes the generators' `--check` and `Tools/check_skills.py`: `.gitattributes` checks text files
  out with LF whatever `core.autocrlf` says.
- The documentation names live tools where it named retired ones.

## 2.11.1 - 2026-11-13

### Fixed

- **A full unity build compiles again.** In a unity blob that also includes the Windows headers, the `TokenSource`
  helper of `McpAgentClients.cpp` collided with `winnt.h`'s `TokenSource` enumerator (C2872). It is now
  `ClientTokenSource`. This shows up when building from a git clone with adaptive unity off. ([#70](https://github.com/CarlxsMG/UEAgent/issues/70))

## 2.11.0 - 2026-11-11

The capture tools return their picture to the agent, new tools drive source control, the C++ compile and tests to a
verdict, Play-in-Editor can be paused and stepped, and a user can turn tools off or put the server in read-only mode.

### Added

- **The capture tools return the picture they take.** `capture_viewport`, `capture_high_res_screenshot`,
  `capture_pie_screenshot`, `render_widget_preview` and `generate_asset_thumbnail` answer with an MCP `image` block
  after the JSON text block, so an agent sees the picture without reading files. A picture over 1568 px or about
  1 MB is sent as a smaller JPEG copy and the file keeps its full resolution; the JSON says what happened
  (`image_returned`, `image_width`, `image_height`, `image_note`). `execute_batch` returns its items' images, at
  most 4. Turn it off per call (`return_image: false`), per user (**Return images** in Editor Preferences > Plugins
  > UEAgent, with the size limits) or per client (`?images=off` in the server URL). `generate_asset_thumbnail`
  writes the thumbnail to `Saved/MCP/Thumbnails/` and returns its `file_path`; every existing field stays. ([#66](https://github.com/CarlxsMG/UEAgent/issues/66))
- **Source control tools**, in a new `SourceControl` domain, through the editor's own provider (Perforce, Git...):
  `get_source_control_file_status` and `list_source_control_changes` read file state and local changes;
  `checkout_files`, `add_files_to_source_control` and `revert_files` (which reloads the reverted packages) change
  it; `start_source_control_submit`, `get_source_control_submit_status` and `cancel_source_control_submit` submit
  saved files asynchronously, one submit at a time; `get_source_control_history` reads a file's revisions. Files are
  named by content path (`asset_paths`) or disk path (`files`). With revision control disabled the readers answer
  `enabled: false` and the writes refuse; paths under a Read Only Content Root are refused, and `revert_files` and
  the submit are refused during Play-in-Editor without `force`. ([#63](https://github.com/CarlxsMG/UEAgent/issues/63))
- **The C++ loop, in a new `Code` domain.** `start_cpp_compile` compiles the running editor's modules with Live Coding
  and returns at once; `get_cpp_compile_status` polls it and answers `success`, `no_changes`, `failure` or
  `cancelled` with the compiler's `errors` and `warnings` (file, line, column, code, message). Live Coding keeps the
  compiler's output out of the editor log, so they are read from the UnrealBuildTool log of that compile. Hot reload
  runs only with `mode: "hot_reload"`, never on its own. `set_live_coding_enabled` turns Live Coding on for the
  session (an editor started with `-unattended` does not start it), and `create_cpp_class` writes the header and
  source of a new class into a project module, without regenerating project files or compiling. Both writers are
  refused during Play-in-Editor without `force`, and `start_cpp_compile` runs code: with code execution
  off it is refused. ([#64](https://github.com/CarlxsMG/UEAgent/issues/64))
- **Tests run to a verdict.** `run_automation_test` runs a test that needs several ticks (Play-in-Editor, a map load, a
  wait) instead of skipping it, and `run_functional_test_in_pie` runs the Functional Test in a Play session instead of
  only placing it. Both start the test and answer; `get_automation_test_results` and the new
  `get_functional_test_status` are the polls, and the new `cancel_automation_test` stops either. A test that outlives
  its `timeout_seconds` is stopped with `timed_out: true`. While one runs, a second test, `start_play_in_editor`,
  `stop_play_in_editor` and `load_level` are refused with a message naming it. A latent automation test is refused
  while the open level has unsaved changes, unless `force: true`, since a test that opens a map discards them. ([#65](https://github.com/CarlxsMG/UEAgent/issues/65))
- **`pause_play_in_editor`, `resume_play_in_editor` and `step_play_in_editor_frame`** (pack `play`) pause a
  Play-in-Editor session, resume it, and advance it a number of frames, so state can be read at a fixed frame. Like
  `stop_play_in_editor`, they need `force: true` on a session another session started. ([#65](https://github.com/CarlxsMG/UEAgent/issues/65))
- **Read-only mode, and turning off tools, domains and code execution** (Editor Preferences > Plugins > UEAgent >
  Permissions, per user). Read-only mode lets an agent run only the tools that read, or that only capture an image
  under `Saved`; `-McpReadOnly` on the command line or `UEAGENT_READONLY=1` turns it on, and the status bar shows it
  (`MCP · 55561 · read-only`) with a toggle in its menu. **Allow code execution** off refuses the seven tools that run
  code or a process, and **Disabled domains** and **Disabled tools** turn tools off by domain or name. A tool that is
  off is left out of `tools/list` (core, full and compact) and `find_tools`, and is refused with
  `refused_by: "policy"` however it is called: directly, through `call_tool`, as an `execute_batch` item, or by an
  old or retired name. The internal reads of the preconditions and the readback still run. A change rebuilds the
  lists at once and reaches a session as `notifications/tools/list_changed` on its next request that accepts SSE;
  `initialize` opens a session and announces `listChanged` in every mode. `mcp.readonly 0|1` and `mcp.policy` set it
  from the console, and `mcp.http.status` prints it. ([#67](https://github.com/CarlxsMG/UEAgent/issues/67))
- `Tools/check_tool_count.py` checks the tool counts the README, its Spanish version, the documentation and the
  plugin's description state against the catalog: a count above the tools listed, or more than one hundred below
  their number rounded down to the hundred, fails. It runs in CI with the documentation checks. ([#68](https://github.com/CarlxsMG/UEAgent/issues/68))

### Changed

- `get_source_control_status` moves from the `Export` domain to `SourceControl`, with the same name and reply: a
  client that enabled `Export` to reach it enables `SourceControl` ([#63](https://github.com/CarlxsMG/UEAgent/issues/63)).
- The test and Play-in-Editor tools report a test that is still running, and a paused session ([#65](https://github.com/CarlxsMG/UEAgent/issues/65)):
  - `run_automation_test` answers verdict `"running"` with `completed: false` and `running: true` for a latent test,
    where it answered `"skipped"`. New parameters `timeout_seconds` (default 300) and `force`.
  - `get_automation_test_results` adds `running`, `elapsed_seconds` and `timed_out`, and `canceled` with verdict
    `"canceled"` for a test `cancel_automation_test` stopped; while a test runs it answers verdict `"running"`.
  - `run_functional_test_in_pie` answers verdict `"running"` where it answered `"not_run"`, starts a Play session instead
    of Simulate, runs the test, and by default leaves no actor in the editor level (it spawns the test into the session
    and removes it afterwards; `keep_actor: true` places it in the level as before). It adds `keep_actor` and
    `timeout_seconds` (default 120) to its parameters and reply; the final verdict and `test_result` come from
    `get_functional_test_status`.
  - `is_play_in_editor_active` adds `is_paused` and `frames_pending`, and `status` can be `"Paused"`.

### Fixed

- **`remove_undo_barrier` answered `success: true` when there was no barrier to remove.** A single pop with no
  barrier now fails, with an error that says there was none; with `all: true` and none, it still succeeds, with
  `removed: false` and a note. The other fields keep their place, so callers that read `removed` see no other
  change. `set_undo_barrier` answers `success` from its barrier read back at the cursor. ([#68](https://github.com/CarlxsMG/UEAgent/issues/68))
- **`add_impulse_to_actor` answered `applied: true` when nothing moved.** An impulse moves only a body that
  simulates physics in a world that steps it, and the editor world never steps physics. `applied` now says whether
  the body simulates in such a world, and the reply adds `simulating_physics`, `world` and, when nothing was applied,
  a note that says why and what to do. `success` stays `true`: the call ran and changed nothing. A new `world`
  parameter (`"pie"`, `"server"`, `"client"`, `"pie:N"`) applies the impulse during Play-in-Editor, where bodies
  simulate. ([#68](https://github.com/CarlxsMG/UEAgent/issues/68))
- The plugin's description said "more than 1,600 tools" while the catalog listed 1,549; it says "more than 1,500"
  ([#68](https://github.com/CarlxsMG/UEAgent/issues/68)).

## 2.10.1 - 2026-11-05

A client that cannot get past `initialize` through a proxy, antivirus or VPN has a setting to try, and the log says
what the server sent.

### Added

- **HTTP keep-alive**, in **Editor Preferences > Plugins > UEAgent**, on by default. Off, each response says
  `Connection: close` and the server closes its connection after it. It is for a proxy, antivirus or VPN between the
  client and the editor that relays a response only once the connection closes: there the client times out while it
  connects, and the editor log shows its `initialize` arriving again every few seconds. `-McpHttpNoKeepAlive` on the
  command line turns it off too. It applies when the server starts, and the startup line and `mcp.http.status` say
  when it is off.
- At Verbose, `LogUEAgentHttp` logs each response once the network has taken all of it, with the request, the status,
  the body's size and whether the connection stays open: `conn 12: POST /mcp initialize -> 200, 1834 body bytes,
  keep-alive`. It also logs when each connection opens and closes. `log LogUEAgentHttp Verbose` in the editor console
  shows them.
- [Troubleshooting](docs/troubleshooting.md#a-client-connects-but-times-out) has a section for a client that connects
  but times out: the proxy variables (`NO_PROXY=127.0.0.1,localhost`, in Claude Code's `env` settings too), the
  antivirus or VPN, and the curl, socket and netstat checks that tell them apart.

### Fixed

- **A response the server could not send left no trace.** When sending failed, the connection closed without a log
  line, so the log could not tell a response the server never finished from one that was lost on the way to the
  client. The server now logs a warning with the request, how many of the response's bytes left, and the socket's
  error.

### Changed

- A response's head and body leave in one send, so a small response is one TCP segment.

## 2.10.0 - 2026-11-03

`get_properties` and `set_properties` reach nested properties by path, a new tool changes the type of a Blueprint
function's parameter, and `add_function_parameter` takes maps and works on custom events.

### Added

- **`set_function_parameter_type`**, in the `blueprint_authoring` pack: the type picker of a parameter in the Details
  panel. It changes the type of an input or output of a Blueprint function, macro or custom event and keeps its name,
  its place and the links that still fit, which removing the parameter and adding it again does not. Every loaded
  call site is rebuilt, in other Blueprints too, and each link the new type no longer allows is broken and listed
  (`links_broken`, with the node and pin at both ends), so it can be rewired. The parameter's default value is
  cleared, as the editor clears it. It refuses a signature declared somewhere else: an interface's function, a parent
  class's function, or the event dispatcher a custom event is bound to. The same type again changes nothing
  (`changed: false`).
- **Property paths in `get_properties` and `set_properties`.** A name can now be a path into the object:
  `StaticMeshComponent.RelativeScale3D.X`, `BodyInstance.MassInKgOverride`, `Tags[1]`. A path goes through struct
  fields, array elements and object references such as a component. A write tells the object that holds the last
  property about the change as the Details panel does (`PreEditChange` and `PostEditChangeChainProperty` with the
  whole chain), so a component updates as it does when the value is edited by hand. `get_properties` says why a path
  failed in `path_errors`.
- `add_function_parameter` takes a map, `"Map<Name,int>"`, with a key type that can be hashed. Arrays and sets were
  already accepted.
- `add_function_parameter` and `remove_function_parameter` work on custom events, Server and Client RPC events
  included. A custom event has inputs only, and one bound to an event dispatcher is refused, because it keeps the
  dispatcher's signature.
- `add_function_parameter` returns the type of the pin it made, `pin_type` and `container`, read from the node after
  it is rebuilt, and fails if the pin is not there.

### Fixed

- **A false warning on every `add_function_parameter` call.** Each reply carried a note saying the tool could not
  make array parameters, that "an array parameter comes out scalar", and that there was no
  `remove_function_parameter`. None of it was true: an array or set parameter comes out as a container, and
  `remove_function_parameter` exists. The note is gone. In its place, the call fails when `param_type` asks for a
  container and the pin made has none.
- The descriptions of `add_function_parameter`, `rename_function_parameter` and `add_blueprint_variable` repeated the
  same limits, and now say what the tools do.

## 2.9.0 - 2026-10-27

A new tool turns actors placed in the level into a reusable Blueprint, and undo no longer breaks an asset a call has
just made.

### Fixed

- **Undoing a call that made an asset left that asset broken in memory.** Each tool call is one undo step, and that
  step recorded the new asset's objects a moment after they were made, so undoing it put them back that way. A
  Blueprint, Widget Blueprint or material function came back with no parent class or construction script, so
  `load_asset` returned nothing for it, and the next save would have written it like that. A material was changed
  too. A call that makes an asset now has no undo step, as making an asset in the editor has none: its reply says so
  (`undo_step`), and `delete_asset` removes the asset. The fix is in the dispatcher, so it covers every tool that
  makes an asset. A spawned actor is not an asset here and keeps its undo step, World Partition levels included.
- For the same reason, `end_transaction` closes a transaction that made an asset without an undo entry, and
  `cancel_transaction` does not roll one back. Each says so in a note.

### Added

- **`create_blueprint_from_actors`**, in the `blueprint_authoring` pack: the editor's **Convert Selection to Blueprint
  Class** for an agent. It takes actors by name or label and makes one Blueprint asset from them in one of the three
  ways the editor's dialog offers:
  - `harvest`, the default, copies the components of every actor into one Actor Blueprint. The actors' own classes
    do not come along: the reply names the Blueprint actors whose variables, functions and graphs stay behind
    (`logic_not_carried`) and the components a Blueprint cannot hold (`skipped_components`), and the copied scene
    components become Movable, as in the editor.
  - `child_actors` keeps each actor whole, class and logic included, as a Child Actor component.
  - `subclass` makes a child of one actor's class, with that actor's edited values as defaults.

  By default it saves the asset and replaces the actors with one instance of it, then measures that the instance
  shows what the actors showed in the same place (`placement`). Undo brings the actors back and keeps the asset. It
  refuses, before changing anything, during Play-in-Editor, inside an open undo transaction, over an existing asset,
  for an actor it cannot find or a label several actors share, for actors in different levels, and for a mode that
  does not fit the actors.
- The `blueprint_authoring` pack's description says it also makes Blueprints from actors placed in the level.

Every promise of the description was checked on both engines with a new set of checks, the example call included.
One of them found that undoing a transaction that holds the new asset leaves the Blueprint broken in memory, with
no construction script and an invalid class; so the tool runs outside the per-call undo step, like the editor's
dialog, and refuses a call inside a transaction someone else opened.

## 2.8.2 - 2026-10-25

Undo works on every node `add_graph_node` makes, and four of the default tools say what they do to the editor.

### Fixed

- **Undo left half a link behind on nodes the tools had made.** Function call, variable get and set, self,
  spawn-actor and create-widget nodes from `add_graph_node` and `build_blueprint_graph`, the node of
  `add_enhanced_input_action_node`, and the nodes `set_anim_transition_rule_from_comparison` adds were created without
  the transactional flag the editor gives its own nodes, so undo could not restore them. Undoing a `connect_pins` that
  had replaced a link left the new node still linked on its side only, and undoing `set_pin_default_value` on one of
  them changed nothing. New nodes now get the flag. A node made by an earlier version gets it when its Blueprint is
  opened in the Blueprint editor.

### Changed

- **`compile_blueprint` says what undo does after a compile.** Undo takes back the edit before the compile, not the
  compile: the class keeps the compiled code until the next compile, so compile again after an undo. It also says
  what `force` does: it only matters during Play-in-Editor.
- **`connect_pins` says when a link replaces another.** An exec output and a data input hold one link each, so
  linking one that is already linked drops its old link. Each call is one undo step, and undo puts the old link
  back.
- **`add_graph_node` says where each argument's value comes from**, such as `event_name` from
  `list_overridable_functions` and `struct_type` from `list_structs`, and which one wins when two are given. The list of
  which arguments each `node_type` takes is gone from the description: the parameters already say it.
- **`describe_tool` says it reads the catalog the server loads when it starts**, so repeating it is cheap and nothing
  limits it.

Every new fact was checked on both engines with a new set of checks.

## 2.8.1 - 2026-10-24

Clearer descriptions for twelve of the 15 tools a client lists by default. No tool behaves differently.

### Changed

- **Ten core tools and two meta-tools are rewritten:** `find_assets_by_name`, `get_object_info`, `set_properties`,
  `save_asset`, `undo`, `execute_python`, `get_graph_nodes`, `add_graph_node`, `connect_pins`, `compile_blueprint`,
  `find_tools` and `describe_tool`.
  - Each says where its arguments come from and how they combine, with an example call, instead of restating the
    schema.
  - They are shorter (15-40%), with no capitals for emphasis and no reply fields repeated in the prose.
  - Every example call was run as written on both engines, and every new fact was checked against the code.
- **`compile_blueprint` says what a compile costs.** It blocks the editor, recompiles the bytecode of the Blueprints
  that depend on it, reinstances its class's instances and runs a garbage collection afterwards.
- **`find_tools` documents `limit`, `more` and `next`.** **`describe_tool`** says that a current tool's name always
  means that tool, and that spaces around a name are ignored.
- **`add_graph_node` lists which arguments each `node_type` takes**, in one paragraph, instead of leaving it to the
  schema.

## 2.8.0 - 2026-10-24

The server serves UEAgent's skills as MCP prompts and resources, and a new skill, `ueagent-tool-map`, tells an agent
which tool, pack or domain covers a task. A client with only the default 15 tools can now see what the rest of them
do.

### Added

- **Prompts.** `prompts/list` has one prompt per skill, named like it, with an optional `request` argument.
  `prompts/get` sends the skill to the agent as a user message, with the request and the skill's other files. Claude
  Code shows them as `/mcp__unreal__<skill>`, and Cursor, VS Code, Gemini CLI and Zed list them too.
- **Resources.** `ueagent://guide` is the tool map, `ueagent://skills/<name>` each other skill, and
  `ueagent://skills/<name>/<file>` a file of one.
  - A URI is only looked up among the shipped skills, never followed as a path. One that is not listed is error
    `-32002`, with the URI in `data`.
  - `resources/templates/list` answers an empty list.
- **The `ueagent-tool-map` skill.** It lists the core tools, the order of a task (find, read, change, check, compile,
  save, undo), where to start each common task, and the packs and domains with what each one covers.
  - Its tables are generated from the catalog by `Tools/codegen_tool_map.py`, which CI checks.
  - The server's instructions point every agent to it.
- **`find_tools` says what each domain covers.** With no arguments, each domain comes with a `description`.
  - The phrases live in `DOMAINS` in `Tools/codegen_command_catalog.py`, and a domain without one fails the catalog
    check.
  - The [tool reference](docs/tools/README.md) uses the same phrases. They replace its own list, which had gone stale:
    it said the Lighting domain sets lights, fog and post process, which `set_properties` does.
- **`Tools/catalog_server.py` serves the same prompts and resources,** so a directory that inspects the server without
  an editor lists them. `--compare` checks every prompt and resource against a running editor.

### Changed

- **Three descriptions say more.**
  - `get_graph_nodes` reads unsaved edits, loads the asset from disk and compiles nothing.
  - `set_properties` has an example call.
  - `save_asset` says where `path` comes from, and how `readonly_roots` and `refuse_readonly` combine.

### Fixed

- **`add_graph_node` was marked idempotent**, although every call adds a node. Only `event` and `custom_event` give
  back the node that is already there. Its `idempotentHint` is now false, and its description says so.

## 2.7.0 - 2026-10-24

A client lists 15 tools by default: 11 core tools and the four that reach the rest. The tools that left the list are
one call away in packs, small sets of tools for one job that `enable_toolset` adds by name.

### Changed

- **The core list holds 11 tools:** `find_assets_by_name`, `get_object_info`, `set_properties`, `save_asset`, `undo`,
  `execute_python`, `get_graph_nodes`, `add_graph_node`, `connect_pins`, `set_pin_default_value` and
  `compile_blueprint`. With `find_tools`, `describe_tool`, `call_tool` and `enable_toolset`, a client lists 15 tools
  by default instead of 39. The 24 that left still run through `call_tool`, and `?tools=all` still lists every tool.
- **New descriptions for the 11 core tools and the four meta-tools.** In short paragraphs, each one says when to use
  the tool and which sibling to use instead, what its arguments mean beyond the schema, and what it refuses, without
  repeating the schema or the shape of the reply. Every fact in them was checked against the handler.
- **The meta-tools carry all four annotations.** `call_tool` is marked destructive and open-world, since it runs any
  tool. `find_tools`, `describe_tool` and `enable_toolset` are marked read-only: `enable_toolset` changes only which
  tools the connection lists.

### Added

- **Packs.** `enable_toolset` takes `packs` as well as `domains`. `actors`, `levels`, `play`, `assets`,
  `blueprint_authoring` and `data_tables` hold 2 to 6 tools each: 21 of the 24 that left the core list, plus
  `save_level` and `build_blueprint_graph`.
  - `find_tools` with no arguments lists the packs with their tools.
  - `?packs=actors`, or `?domains=actors`, lists a pack from the start.
  - A tool that is both in a pack and in an enabled domain counts once in `tools_added`.
  - The [tool reference](docs/tools/README.md) lists each pack's tools and marks each tool's pack.
- **Two tags for a handler's annotation:** `//   @pack <name>` puts the tool in a pack, and `//   @para <text>` adds a
  paragraph to its description (see [CONTRIBUTING](CONTRIBUTING.md)).

### Fixed

- **`execute_python`'s `capture_output` did nothing**, although its description said it chose how the code ran. The
  output is always captured, and `mode` decides whether the code runs as a script or as one statement. The parameter
  is still accepted, and its description now says it has no effect.

## 2.6.0 - 2026-10-23

The editor connects OpenCode, as it already connected Cursor, VS Code and Antigravity CLI.

### Added

- **OpenCode in Connect.** **MCP · 55561 > Connect another client > Connect OpenCode**, or `mcp.clients.connect
  opencode` in the console, writes the `unreal` entry of `opencode.json` in the project folder: `"type": "remote"` and
  the server's URL, so OpenCode gets the core list. Only that entry is written: the rest of the file and its layout
  stay as they were, and a new file starts with OpenCode's `$schema`.
  - An old `local` entry under `unreal` becomes remote, without its `command` and `environment`.
  - An entry that points here with `"enabled": false` shows as switched off, and Connect turns it on.
  - With an auth token, the entry sends `Bearer {env:UEAGENT_TOKEN}` and sets `"oauth": false`, so a missing token
    does not start an OAuth sign-in.
- **OpenCode reads the skills in `.agents/skills`**, so the menu and the docs name it next to Codex, Cursor, VS Code,
  Antigravity CLI and Gemini CLI.
- The [client guide](docs/clients.md) has an OpenCode tab, and `llms-install.md` the console commands for it.

## 2.5.1 - 2026-10-22

Python stops being the way around the plugin's checks. While Play-in-Editor runs, a script's calls that compile a
Blueprint or save do not run. A script that raises fails the call. The agent instructions point a client to
`find_tools` before it writes a script.

### Changed

- **The agent instructions and the Python tools' descriptions say Python is for what no tool does.** On the core list
  a client sees 35 tools, so "no tool fits" came up far more often than it should. The instructions now send it to
  `find_tools` first, since most tools are not in that list.
- **A script that only enumerates actors gets a `hint`** naming `get_actor_properties_by_class`, which reads actors of
  a class with their properties in one call and says which world answered. A script that calls anything that changes
  them gets no hint, and nothing is refused.
- The agent instructions name `get_object_info` for a whole component: `get_component_properties` retired in 2.5.0.

### Fixed

- **While Play-in-Editor ran, a script could compile a Blueprint or save.** The plugin refuses its own compile and
  save tools during PIE, and Python reached the same engine functions. A compile during PIE kills the editor when PIE
  ends, and a save during PIE answers success without writing anything.
  - While PIE runs, `execute_python` and `execute_python_file` now swap the native code of these functions for a stub
    that does not run them:
    - `BlueprintEditorLibrary.compile_blueprint`;
    - the save functions of `EditorAssetLibrary`, `EditorAssetSubsystem`, `EditorLoadingAndSavingUtils`,
      `EditorLevelLibrary` and `LevelEditorSubsystem`.
  - The script gets a `RuntimeError` at that call, however it reached the function.
  - The tool call fails and lists what did not run in `pie_refused`, even when the script catches the error.
  - Saving a game to a slot, and everything else a script does during PIE, runs as before.
- **A script that raised answered `success: true`**, with `python_success: false` and the traceback inside. It now
  fails the call, and the error names the exception. The payload still has `python_success` and the traceback in
  `command_result`.
- **`execute_python_file` skipped the checks for calls known to crash the editor**, such as `TextureExporterPNG`,
  `SkeletalMergingLibrary.merge_meshes` and `request_auto_rigging`. It now reads the file and refuses those calls the
  way `execute_python` does.

## 2.5.0 - 2026-10-22

A client now lists 35 core tools instead of 1,622, and reaches the rest when it needs them. The six graph tools edit
every kind of graph asset, the property tools reach an asset's sub-objects, 75 tools that overlapped them leave the
list, and 10 tools get the verb their operation calls for. Every old name keeps working until 3.0.

### Changed

- **The core tool list is the default.** `tools/list` carries 35 core tools and 4 meta-tools: the core covers assets,
  actors and levels, any object's properties, Blueprint and other asset graphs, data tables, Play-in-Editor and Python.
  The meta-tools reach everything else: `find_tools` searches every tool, `describe_tool` gives one tool's schema,
  `call_tool` runs any tool, and the new `enable_toolset` adds whole domains to the client's list for its session.
  - The server announces the change with `notifications/tools/list_changed`, so a client that supports it shows the
    new tools straight away.
  - `initialize` on the core list opens a session (`Mcp-Session-Id`), which remembers the domains a client enabled.
  - `?domains=Material,Animation` at the end of the URL lists those domains from the start.
  - `?tools=all` gives a client every tool again, and `?tools=compact` only the first three meta-tools.
  - `UEAGENT_TOOLS=all` or `UEAGENT_TOOLS=compact` changes the default for every client.
  - **Connect** writes the server's own URL for every client, so the core list. Claude Code loads tools on demand:
    add `?tools=all` to its URL to give it every tool directly.
- **One graph API for every graph asset.** `get_graph_nodes`, `add_graph_node`, `remove_graph_node`, `connect_pins`,
  `disconnect_pin` and `set_pin_default_value` take `asset_path` (`blueprint_name` is still accepted). Besides
  Blueprints they now edit materials, material functions, sound cues, MetaSound Sources, PCG graphs and Control Rigs,
  through each editor's own tool, so its saves, checks and replies apply.
  - In an Animation Blueprint, `connect_pins` uses the graph's own schema, so pose links work, and `add_graph_node`
    takes any graph node class (`AnimGraphNode_Slot`).
  - The node ids `@input` and `@output` name a graph's own input and output: a material's main inputs, a sound cue's
    first node, a MetaSound's graph inputs and outputs, a PCG graph's input and output nodes.
  - `disconnect_pin` can break one link (`linked_node_id`, `linked_pin`) instead of every link of the pin.
  - `get_graph_nodes` gives every node its `object_path`, which the property tools take.
- **Sub-objects in the property tools.** `get_properties`, `set_properties` and `get_object_info` take the
  `object_path` the readers now give for each sub-object: graph nodes, material expressions, sound cue nodes, PCG node
  settings (`settings_path`), behavior tree nodes, Niagara renderers and simulation stages, camera rig nodes, Mass
  traits and physics bodies. `"/Game/Asset:SubObject"` works too. After a write, `set_properties` finishes the owning
  asset as its editor does: a graph node is reconstructed and its Blueprint marked modified, a sound cue recaches its
  values, a Niagara system recompiles.
- **75 tools leave the list.** They overlapped the graph and property tools above, and still run under their own names
  until 3.0. The [retired names](docs/tools/retired.md) page says which listed tool does the same, with the call.
  - Graph tools (44): `add_anim_graph_node`, `add_metasound_node`, `add_pcg_node`, `add_pcg_subgraph_node`,
    `add_rigvm_link`, `add_rigvm_node`, `add_sound_cue_node`, `connect_anim_graph_pins`,
    `connect_material_expressions`, `connect_material_function_pins`, `connect_metasound_graph_input_to_node`,
    `connect_metasound_graph_input_to_output`, `connect_metasound_node_to_graph_output`, `connect_metasound_nodes`,
    `connect_pcg_nodes`, `connect_sound_cue_nodes`, `connect_substrate_slab_to_material`,
    `connect_to_material_output`, `create_material_expression`, `create_substrate_slab_node`,
    `delete_material_expression`, `disconnect_anim_graph_pins`, `disconnect_material_expressions`,
    `disconnect_metasound_graph_input_from_output`, `disconnect_metasound_node_from_graph_output`,
    `disconnect_metasound_nodes`, `disconnect_pcg_nodes`, `disconnect_sound_cue_nodes`,
    `disconnect_to_material_output`, `get_material_graph_info`, `get_metasound_node_info`, `get_pcg_graph_info`,
    `get_rigvm_graph`, `get_sound_cue_graph`, `list_metasound_connections`, `list_metasound_nodes`,
    `remove_metasound_node`, `remove_pcg_node`, `remove_rigvm_link`, `remove_rigvm_node`, `remove_sound_cue_node`,
    `set_metasound_node_input_default`, `set_rigvm_pin_default`, `set_sound_cue_first_node`.
  - Property tools (31): `get_anim_graph_node_properties`, `get_behavior_tree_node_properties`,
    `get_cine_camera_settings`, `get_component_properties`, `get_input_settings`, `get_interchange_project_settings`,
    `get_landscape_grass_type_properties`, `get_light_properties`, `get_mass_trait_property`,
    `get_pcg_node_properties`, `get_post_process_settings`, `get_property_access_path`, `get_recast_navmesh_settings`,
    `get_reflection_capture_properties`, `get_sound_class_properties`, `set_anim_additive_settings`,
    `set_anim_graph_node_property`, `set_audio_3d_settings`, `set_camera_node_parameters`,
    `set_geometry_collection_connection_settings`, `set_hlod_layer_settings`, `set_mass_trait_property`,
    `set_material_expression_property`, `set_modulation_generator_settings`, `set_modulation_parameter_settings`,
    `set_niagara_renderer_properties`, `set_pcg_node_properties`,
    `set_recast_navmesh_settings`, `set_sound_cue_node_properties`, `set_submix_effect_settings`,
    `set_texture_settings`.
- **10 tools renamed to their verb.** `add_` puts a part in and `remove_` takes it out; `delete_` is for what
  `create_` makes. The old names run the new tools.
  - `delete_node` → `remove_graph_node`, `delete_blueprint_variable` → `remove_blueprint_variable`,
    `delete_curve_table_row` → `remove_curve_table_row`, `delete_data_table_row` → `remove_data_table_row`,
    `delete_material_function_input` → `remove_material_function_input`,
    `delete_material_function_output` → `remove_material_function_output`,
    `delete_mesh_triangles` → `remove_mesh_triangles`.
  - `compare_objects` → `diff_objects`, `compare_asset_versions` → `diff_asset_versions`,
    `does_foliage_type_exist` → `is_foliage_type_loadable`.
  - The catalog generator refuses a `delete_` tool next to an `add_` tool for the same thing, and `compare_` as a
    verb. The agent instructions say when to use `diff_`, `execute_` and `run_`.
- `set_metasound_graph_input_default` takes its value as text too, read as the input's own type.
- `connect_to_material_output` marks the material dirty.

### Fixed

- **A tool that hands its call to another reported a refusal as success.** When the PIE guard or a precondition refused
  the inner call, the outer tool answered success. It now fails, with the refusal's detail under `data`.
- **The graph tools edited a Control Rig as a plain Blueprint**, and could add an EventGraph page to it. They now edit
  its rig graph.
- `connect_material_function_pins` ignored `from_pin` and always wired the source's first output.
- `connect_to_material_output` wired `FrontMaterial` while Substrate was disabled; it now refuses.
- `set_rigvm_pin_default` compiled and saved after a value that did not land, and answered success. That is now an
  error, and nothing is compiled or saved.
- `set_metasound_node_input_default` reported `value_set: true` without comparing the value read back.
- `connect_pcg_nodes` answered success after a failed save.
- `remove_metasound_node` removed a graph input or output node and left the input or output declared with no node. It
  now refuses and names the tool that removes the input or output.
- `get_rigvm_graph` now lists each pin's default value and links; it only counted the links before.
- `get_material_graph_info` now lists each expression's output names, which `connect_pins` takes as `source_pin`.

## 2.4.3 - 2026-10-21

The 134 tool definitions Glama scored below 4 now say when to use the tool, what each parameter takes and what it
does. Rewriting them against their code found 58 defects, all fixed here: one of them killed the editor.

### Changed

- **134 tool definitions explain their use**: when to use the tool and what to use instead, what each parameter
  takes, and what is undone, saved or refused. Nine annotations move to match the code.
- **`run_functional_test_in_pie` reports what it can see.** It never ran the test: a Simulate session has no player
  controller, so the functional test manager cannot start a test there. It reads the test actor's `Result` in a
  session that is already running (pass, fail, running, not_run, unknown) instead of always saying "pass". It stops
  only a session it started, never one you had running. A test name must match one class exactly; a name that
  matches several is refused with the candidates.
- **These tools no longer delete whatever asset is at the path.** They refuse an existing asset and name its class:
  `create_texture_2d_from_data`, `create_texture_2d_array`, `create_render_target_2d_array`,
  `create_render_target_cube`, `create_static_texture_from_render_target`.
- **The streaming level tools match a path exactly.** `add_streaming_level`, `remove_streaming_level`,
  `set_streaming_level_loaded`, `set_streaming_level_visible` and `spawn_level_streaming_volume` used to fall back to
  the leaf name, and could act on a different level of the same name. A bare name that several levels share is
  refused.
- `set_cvars_from_json` reads each value back, so `applied` counts only what the cvar holds, with a `results` list.
  A JSON `true`/`false` sets an integer cvar to 1/0 (it used to read as 0), and any error makes the call fail.
- `create_render_job` and `render_sequence_to_movie` use the open editor level when no `map_path` is given, as their
  descriptions said, and refuse a map the renderer would reject (not a package path, or an unsaved level).
  `render_sequence_to_movie` reports `render_state`: it waits for PIE, renders, or ends without rendering (a
  failure).
- `list_metasound_node_types` takes `name_filter` and `max_results`. The full list is too long to come back inline.
- `set_chooser_row_outcome` writes the row's result, the value `evaluate_chooser_table` returns; it used to write
  only the first output column's cell.
- `generate_blueprint_docs` lists the components of the Components panel, and labels every Blueprint type and
  compile state. `create_asset_documentation` matches subclasses: a SoundCue is audio, a material instance is a
  material.
- `list_engine_ini_sections` honours `include_base`: false lists only the project's own sections.
- `play_widget_animation` refuses an unknown `play_mode`, a negative `num_loops` and a bad world selector; 0 loops
  until stopped, as in the engine.
- `is_point_inside_mesh` and `remove_section` refuse a malformed `query_point` or an unknown `track_type`, which
  they used to read as `[0,0,0]` or ignore.
- `validate_asset` counts the validators that ran (`validators_run`), not those enabled.
- `get_material_parameter_collection_instance_info` counts real overrides.
- `list_task_types` and its condition and evaluator siblings give each struct's real path.

### Fixed

- **`subscribe_to_delegate` killed the editor on a component's sparse delegate**, such as `OnComponentHit`. Sparse
  delegates are refused now by property type, and the name check ignores case.
- **These reported success, or a result, they had not measured:**
  - `refresh_data_registry_map` and `deactivate_external_subsystem` / `activate_external_subsystem` said `true`;
    they now compare before and after.
  - `remove_motion_warping_component`, `set_behavior_class` and `set_physics_constraint_limits` hard-coded their
    result; they read it back. `set_physics_constraint_limits` refuses a call with no limit.
  - `set_scalability_quality` said `set` without comparing; a mismatch fails.
  - `set_ability_cost` and `set_ability_cooldown` answered success when the read-back did not match.
  - `reimport_interchange_asset` answered success when nothing was reimported.
  - `remove_streaming_level` answered success with `removed` false.
  - `set_audio_volume` answered success with `volume_set` false.
  - `create_gameplay_effect_asset` reported the requested duration policy for an existing asset, not the asset's.
  - `get_usd_stage_actor_info` counted the actor's own root as a generated component.
  - `start_trace` said timing regions go into the trace; only bookmarks do.
- **These answered success when the save failed:** `remove_state_tree_parameter`, `add_anim_composite_segment`,
  `set_substrate_slab_scalar`. `rename_skeletal_mesh_socket` and `remove_skeletal_mesh_socket` now save the skeleton
  when the socket lives there.
- **Undo now restores** `add_state_task`, `add_consideration`, `add_state_enter_condition`, `set_substrate_slab_scalar`
  (and a bad pin leaves no node behind) and `attach_blueprint_component`, which used to drop its step so that undo
  removed the component added before.
- `set_project_settings_value` and `set_default_game_map` restore the value in memory when it cannot be saved to the
  config file.
- `add_anim_composite_segment` appends when no `start_pos` is given; it used to land at the start.
- `reimport_anim_sequence` checks every recorded source file before reimporting.
- `create_functional_test` refuses a Blueprint at the path that is not a Functional Test, and reports its real parent.
- `insert_usd_sublayer` answers success for a sublayer already there and for an in-memory stage.
- `remove_soundfield_effect` no longer needs a concrete effect class to clear a slot.
- `subscribe_to_delegate` finds an existing subscription by the resolved object, whatever the spelling.
- `disconnect_sound_cue_nodes` also breaks the wire in the cue editor's graph.
- `set_behavior_class` and `create_behavior_config` find a class by its bare name.
- `list_metasound_node_types` reads `is_native` from the MetaSound asset manager and gives each class's asset.

## 2.4.2 - 2026-10-21

The review behind 2.4.1 left eight known defects. This release fixes them, and your agent can now install UEAgent
for you.

### Added

- **Install with your agent.** Paste one line into Claude Code, Cursor, Codex or another agent opened in your
  project, and it installs UEAgent following [llms-install.md](llms-install.md). It finds the engine version,
  downloads and verifies the release, unzips it, opens the editor, connects itself and installs its skills; it asks
  before changing anything and leaves a git clone alone. See the README's Quick start and
  [Install with your agent](docs/agent-install.md).

### Changed

- **The audio component tools see every audio component**, not only each actor's first one. This covers
  `set_audio_volume`, `set_audio_3d_settings`, `play_sound`, `stop_sound`, `set_audio_sound` and the census in
  `get_audio_settings`.
  - A new optional `actor_name` picks the owner when several actors have a component of that name; that ambiguity is
    refused, with the owners listed.
  - The replies name the component they used (`audio_component_path`, `audio_owner_name`).
- **`get_audio_settings` reads every value from the engine.** The device values (sample rate, buffer size, channels,
  mixer) come from the main audio device, or are `null` with a note when there is none. `audio_api` is the module
  that created the device: it always said "XAudio2", and 5.8's Windows default is WASAPI. The fixed values it
  reported as readings (frame rate, bit depth, reverb, occlusion, Doppler…) are gone.
- **The tools that act on a running behavior tree or blackboard look in the PIE world first**, where an AI
  controller runs its tree, and say which world answered (`world`, `world_name`). This covers `run_behavior_tree`,
  `stop_behavior_tree`, `pause_behavior_tree`, `resume_behavior_tree`, `restart_behavior_tree`,
  `set_blackboard_value`, `get_blackboard_value` and `get_blackboard_data` given an actor. Before, only
  `get_behavior_tree_status` did.
- `set_morph_target_deltas` reports the deltas of every LOD it touched (`total_deltas`, `deltas_per_lod`), not only
  LOD 0.

### Fixed

- **`play_sound` and `play_sound_at_location` answered success when nothing played**, for example in an editor
  started with `-NoSound`. They now refuse with the reason. With a device, success means a new active sound was
  measured.
- **`add_blend_space_sample` saved a sample the engine rejected** (another skeleton, a position already taken), with
  the axis already widened. It now refuses before changing anything, and reads the sample back. It also refuses a
  position so far outside the axis that the engine's widening loop would never end.
- **`set_morph_target_deltas` made no undo step.** The engine creates morph targets without the transactional flag;
  the tool now sets it, so undo restores the old deltas. The step records the morph target only. Undoing a step that
  holds the mesh rebuilds the mesh, and the rebuild drops every morph target `create_skeletal_mesh_morph_target`
  added.
- **`remove_niagara_module_from_stack`, `duplicate_niagara_module_in_stack` and `set_niagara_module_enabled` read any
  `script_group` other than "spawn" as "update".** An unknown value is now refused, as `reorder_niagara_modules`
  already did.
- **`save_usd_stage` failed when no layer needed saving.** It now answers success with `layers_saved: 0`. A dirty
  in-memory layer, which has no file to save to, is a failure.
- `add_modulation_input_to_patch` is marked idempotent, as it is: a bus already among the inputs is not added again.
  Its definition and `set_modulation_parameter_settings`'s say when to use them.
- On the documentation site, a pipe inside code in a table showed with a backslash, as in
  `mcp.clients.connect cursor\|vscode\|antigravity` in the console commands. It reads as on GitHub now.

## 2.4.1 - 2026-10-21

The 146 tool definitions Glama scored lowest now say when to use the tool and what it does. Each one was rewritten
against its code, and that review found about 40 tools that reported success for work they had not done, or did
something other than what they said. Those tools are fixed.

### Changed

- **146 tool definitions explain their use.** Each one says:
  - when to use it, and which sibling to use instead (its inverse, the reader that checks it, its prerequisite);
  - what each parameter takes, and where a valid value comes from;
  - what is undone, saved or refused, and what it answers when there is nothing to do.
- `get_uv_health_report` replaces `approx_overlap_count` with `overlapping_triangle_count`, a real UV-space overlap
  test. The old field counted every shared corner. A new `overlap_test_complete` field says whether the test ran in
  full.
- `set_render_job_output` refuses an unknown format, and a resolution with only one side, instead of quietly using
  png or ignoring the resolution. `image_outputs` lists every image format the job will write.
- `list_usd_stage_layers` and `set_usd_edit_target` number the layers the same way. The default edit target is the
  root layer; index 0 used to be the session layer. The list marks the root, session and edit-target layers.
  `save_usd_stage` saves every dirty layer of the stack, not only the root, and reports each one.
- `register_input_key_mapping` and `unregister_input_key_mapping` act on the PIE player's controller and honour
  `player_controller_name`. Without PIE they refuse and say why.
- `remove_state` with `with_descendants` false moves the state's children to its parent; the parameter used to be
  ignored.
- `get_niagara_emitter_data_interfaces` lists the data interfaces the emitter's stacks use, as its name says. The
  emitter dependencies it used to list are a second array.
- `get_component_events` lists the class's real multicast delegates, inherited ones included; it used to return a
  fixed list.
- `list_niagara_modules`, `reorder_niagara_modules`, `remove_niagara_module_from_stack`,
  `duplicate_niagara_module_in_stack` and `set_niagara_module_enabled` work on the chosen stack, with stack
  positions, and read their result back.
  - `reorder_niagara_modules` changes the execution order now; before, it only shuffled the graph's nodes.
  - `remove_niagara_module_from_stack` removes the module's whole group and closes the gap.
- `get_behavior_tree_status` looks in the PIE world first, and says which world answered.
- `get_consideration_info` includes the consideration's instance data.

### Fixed

- **These tools reported success when the save failed:**
  - the StateTree removals: `remove_state`, `remove_task`, `remove_evaluator`, `remove_consideration`,
    `remove_state_transition`, `remove_state_tree_global_task`, `remove_state_enter_condition`,
    `remove_state_transition_condition`;
  - `disconnect_pcg_nodes`, `set_material_usage_flag`, `add_pose_search_channel_to_schema`;
  - `set_submix_effect_settings`, which now also saves a preset that is its own asset;
  - `set_skeletal_mesh_socket_transform`, which now saves the skeleton when the socket lives there.
- **Undo restores these changes**, because `Modify()` now runs before the change instead of after:
  - `set_modulation_patch_bypass`, `add_modulation_input_to_patch`, `remove_modulation_input_from_patch`;
  - `set_modulation_patch_output_parameter`, `set_modulation_parameter_settings`,
    `set_modulation_generator_settings`;
  - `set_static_mesh_socket_transform`.
- **These tools reported a result they had not measured:**
  - `apply_gameplay_effect` said an Instant effect was not applied; `applied` is now the engine's verdict, and a
    new `active` field says whether an effect stays active.
  - `send_gameplay_event_to_actor` hard-coded `sent` and `asc_resolved` and ignored labels. It now finds the actor
    by name or by a label only one actor has, and reports `sent` as measured.
  - `remove_bone` said it had removed a root or virtual bone the engine refused to remove.
  - `create_camera_rig_asset` and `create_camera_asset` said `saved: true` for an asset that already existed.
  - `reimport_asset` answered success when nothing was reimported. A missing source file is now refused before the
    reimport, which could crash the editor.
- **Pose Search:**
  - `build_pose_search_database_index` without waiting answered failure for a build it had started.
  - A database with no animations fails with a message that says so; the engine fails an empty index while its log
    says the build succeeded.
  - `create_pose_search_schema` and `add_pose_search_channel_to_schema` say when the schema does not finalize, and
    why. The default Pose channel needs mannequin bones.
  - `add_pose_search_channel_to_schema` no longer adds a second channel of a type the schema already has.
- **Other fixes:**
  - `create_usd_stage_actor` spawned the actor at scale 0.
  - `add_usd_reference`, `add_usd_payload` and `clear_usd_payloads` sent "/" for an empty target path instead of
    the default prim.
  - `add_water_body_to_zone` and `create_water_body`'s `water_zone_label` made a link that did not persist; they
    now go through the water body's zone override, and `remove_water_body_from_zone` clears it.
  - `get_level_sequences` reported as `total_count` the number it returned, not the number it found;
    `returned_count` is the new field.
  - `get_niagara_emitter_runtime_summary` gave the same module count for every stack.
- `run_eqs_query` and `save_game_to_memory` are marked read-only; they change nothing.
- `Tools/codegen_command_catalog.py` writes the catalog in LF on Windows too.

## 2.4.0 - 2026-10-21

UEAgent updates itself: the editor checks GitHub for a new release, downloads and verifies it, and installs it
when the editor closes, keeping the previous version as a backup.

### Added

- **Updates from the editor.** **MCP · 55561 > Check for updates** asks GitHub for the latest release, and
  **Download and install** downloads the zip for this engine, checks it against the release's `SHA256SUMS.txt`,
  unpacks it into `Saved/UEAgentUpdate` and checks that it holds the new version. The editor holds the plugin's
  DLLs, so the update installs when the editor closes, or right away with **Restart now**, which reopens it
  afterwards. A script (`Resources/Update/apply_update.ps1`) waits for the editor to close and swaps the folders.
  The previous version is kept in `Saved/UEAgentUpdate/Backup`, and if the new one cannot be moved in, the previous
  one is put back. The next startup reports the result, and a failed attempt is tried again at the next exit.
  - A git clone is never overwritten: the menu says to use `git pull`. A copy installed under the engine (Fab, the
    launcher) is updated from the launcher.
  - **Check for updates at startup** (Editor Preferences > Plugins > UEAgent, off by default) asks at most once a
    day and shows a notification only when there is something new.
  - Console: `mcp.update.check`, `mcp.update.status`, `mcp.update.download`, `mcp.update.cancel`.
  - Privacy: GitHub is UEAgent's only connection of its own, made only when you check or turn the startup check on.

- A documentation page, [Choosing an MCP server](docs/choosing.md): how a server inside the editor differs from one
  outside it, and the questions to ask any MCP server for Unreal, with UEAgent's answers and what it does not do.

### Changed

- `Tools/package_release.py --fab` leaves `LICENSE` and `README.md` out of the Fab archive. On Fab, UEAgent is free
  under Fab's Standard License, and those files say MIT; on GitHub it stays MIT.

### Fixed

- The image link previews show (GitHub, the documentation site) said 2,000+ tools, a count from before 2.0. It
  no longer gives a count, which changes with each release, and its source is in `.github/social-preview.html`.

## 2.3.0 - 2026-10-21

One tool per intent, one verb per operation, and every part you can add you can also read and remove. 167 tools that
did what another tool already does leave the list, 39 are renamed, and 38 new tools close the gaps. Nothing breaks: an
old or retired name keeps working until 3.0, and its reply says what to call instead.

### Added

- **`set_properties` reaches what the typed setters did.** The actor can be named by a label only it has, and a
  component by a class only one of its components has (`"Sun.DirectionalLightComponent"`). `save=true` saves an asset,
  and `clamp=true` keeps numbers inside the property's ClampMin/ClampMax and lists what it clamped. A blend space is
  resampled after a write. When a path does not resolve, the error says which part missed and lists the actor's
  components.
- **`spawn_actor` places any actor class**: an engine or plugin class by name or path, or a Blueprint. It writes the
  actor's properties in the same call (`{"ExponentialHeightFogComponent.FogDensity": 0.05}`) and reports
  `has_authority`.
- **One tool for each thing that has settings:**
  - `set_viewport_settings`, `set_section_properties`, `set_sequence_settings`;
  - `set_niagara_emitter_properties`, `set_niagara_component_variable`;
  - `set_gameplay_effect_modifier`, `set_gameplay_effect_component`;
  - `set_motion_warping_target`, and `create_water_body` with a body type.

  `set_material_instance_parameter` also takes static switches, component masks and layer parameters.
  `list_collision_channels` reports the query each custom channel answers to.
- **What could only be added can now be read and removed:**
  - **Widget Blueprints:** `remove_widget_from_blueprint`; widget-animation tracks and keys with
    `get_widget_animation_tracks`, `remove_widget_animation_track`, `remove_widget_animation_keyframe`.
  - **MetaSounds:** wire nodes to each other and to graph inputs with `connect_metasound_nodes` and
    `connect_metasound_graph_input_to_node`; also `disconnect_metasound_nodes`, `list_metasound_connections`,
    `remove_metasound_interface`.
  - **Other audio:** `remove_sound_cue_node`, `remove_submix_effect_from_chain`, `remove_sound_mix_class_override`.
  - **Blueprints:**
    - Timeline tracks: `add_blueprint_timeline_track`, `remove_blueprint_timeline_track`,
      `get_blueprint_timeline_info`.
    - `remove_function_parameter`, `remove_function_local_variable`, `remove_blueprint_macro`,
      `remove_ai_perception_sense`.
  - **Behavior Trees:** a node's settings, such as a MoveTo's blackboard key or a Wait's time, with
    `get_behavior_tree_node_properties` and `set_behavior_tree_node_property`.
  - **Animation and physics:** `remove_montage_segment`, `remove_anim_notify_name`, `remove_rigvm_link`,
    `add_physics_asset_body`, `remove_physics_asset_body`.
  - **Project and world:** `remove_collision_channel`, `remove_collision_profile`, `remove_pcg_graph_parameter`,
    `unload_world_partition_region`, `remove_asset_metadata_tag`, `set_chooser_cell`.
  - **USD:** `clear_usd_payloads`, `remove_usd_variant_set`, `remove_usd_variant`.
  - **Cameras, Niagara and Sequencer:** `remove_camera_node_child`, `remove_niagara_user_parameter`,
    `resume_level_sequence_runtime`.
- **Existing tools reach more:**
  - The section tools reach sections of root tracks (shots, camera cuts, audio, events) without a `binding_guid`.
  - `remove_sequence_track` removes a binding's track or the camera-cut track.
  - `delete_material_expression` and `disconnect_material_expressions` work inside material functions.
  - `add_function_parameter` adds a macro's inputs and outputs.
  - `set_camera_node_parameters` takes a child node.
- **Old and retired names keep working.** A call to one runs as before. Its reply carries `data.retired_name`, which
  names the tool that does the same and how; on a failure, the error text says so too, and so does `describe_tool`.
  These names are left out of `tools/list`, `find_tools` and the reference.
  [Retired names](docs/tools/retired.md) lists them.
- Every file under `Source/` starts with a copyright notice, which Fab requires of a code plugin, and
  `Tools/check_copyright.py` checks it in CI. `Tools/package_release.py --fab` builds the source archive
  Fab takes for an engine version (see RELEASING.md).

### Changed

- **One verb per operation.**

  | Verb | Use |
  |---|---|
  | `get_` | reads one thing |
  | `list_` | enumerates |
  | `find_` | searches |
  | `is_`, `has_` | answer yes or no |
  | `create_` | makes an asset |
  | `add_` | puts a part into an asset or an actor |
  | `spawn_` | places an actor |
  | `set_` | writes |
  | `remove_`, `delete_`, `clear_` | take away |

  39 tools were renamed to follow it, for example:
  - `inspect_object` → `get_object_info`
  - `search_assets_by_pattern` → `find_assets_by_name`
  - `query_gameplay_tags` → `find_gameplay_tags`
  - `configure_replication` → `set_actor_replication`
  - `place_player_start` → `spawn_player_start`

  The server's instructions state the verbs, and the catalog generator refuses a new tool that starts with a synonym.
- `set_properties` refuses a key inside a struct that names no field of it; before, it skipped the key silently.
- The skills use only tools that are still listed.

### Fixed

- `add_comment_node` keeps its text.
- `add_anim_notify_name` records an undo step on a skeleton duplicated from engine content.
- `get_material_graph_info` no longer counts a deleted node as an orphan.
- `add_widget_to_blueprint` named the runtime tool `remove_widget` as its inverse; it now names
  `remove_widget_from_blueprint`.
- Building the plugin warned 148 times that a monolithic header should not be used: three shared headers
  included `Json.h`, and two command families `UMG.h` and `EngineSettings.h`. They include the headers they
  use one by one, as IWYU and Fab require. On 5.7, the build also warned about `USDMemory.h` where the
  `SetMetadata` write opens USD's allocator scope; the warning does not apply there, and is turned off.
- The plugin's description in **Edit > Plugins** said about 2,100 tools, the count before 2.0.
- The documentation site's GitHub box could show an older release for as long as the browser tab lived: the
  theme kept the release, stars and forks for the whole session. It now asks GitHub again after an hour.

### Retired

167 tools, each still callable until 3.0, with its replacement:

| Retired | Use instead |
|---|---|
| Typed setters and readers of lights, fog, sky, clouds, decals, cine cameras, post-process, replication, sounds, Niagara systems, physical materials, montages, foliage types and other assets | `set_properties`, `get_properties` |
| Class-specific spawners | `spawn_actor`, `spawn_box_volume` |
| Per-setting tools for the viewport, Sequencer sections, sequences, Niagara emitters, Niagara component variables, GameplayEffects, material static parameters, motion warping and water bodies | The tools above |
| Four batch twins | `execute_batch` |

[Retired names](docs/tools/retired.md) gives the call that replaces each.

## 2.2.0 - 2026-10-20

UEAgent's skills come with the plugin and work in every client that reads the Agent Skills format,
and the editor connects more clients than Claude Code.

### Added

- **Skills for every client, installed from the editor.** **MCP > Skills** copies UEAgent's skills into
  the project: `.claude/skills` for Claude Code, `.agents/skills` for Codex, Cursor, VS Code,
  Antigravity CLI and Gemini CLI. They ship inside the plugin, so they always name the tools of the
  version installed. Each copy is stamped with that version: the menu offers **Update** after the
  plugin changes, replaces only the folders it installed, and never touches a skill of your own.
  Console: `mcp.skills.status`, `mcp.skills.install`, `mcp.skills.remove`.
- **Two skills to contribute.** `ueagent-report-issue` turns a bug or a missing tool into a GitHub issue,
  with the versions, the call and the editor log, and shows it before opening it. `ueagent-contribute-fix`
  turns a change to the plugin's code into a pull request, following the repository's rules.
- **Connect another client.** The same menu writes the `unreal` entry for Cursor (`.cursor/mcp.json`),
  VS Code (`.vscode/mcp.json`) and Antigravity CLI (`.agents/mcp_config.json`), with the compact tool
  list, and copies the `codex mcp add` command for Codex. As with Claude Code, only that entry is
  written and the rest of the file keeps its layout; with an auth token, Cursor reads it from
  `UEAGENT_TOKEN` and VS Code asks for it once. Console: `mcp.clients.status`, `mcp.clients.connect`.

### Changed

- The skills were renamed with a `ueagent-` prefix (`ueagent-skill-builder`, `ueagent-blueprint-actor`,
  `ueagent-project-audit`, `ueagent-level-lighting`) and no longer use anything only Claude Code
  understands.
- The startup hint appears only when no client of the project is connected.

### Removed

- **The Claude Code plugin marketplace** (`/plugin install ueagent --marketplace CarlxsMG/UEAgent`). It
  always followed the latest code, so its skills could name tools the installed plugin did not have.
  Remove it with `/plugin uninstall ueagent@ueagent` and `/plugin marketplace remove ueagent`, then
  install the skills from the editor's menu.

### Fixed

- `run_automation_test` did not find a test by the name `list_automation_tests` shows first
  (`full_test_path`, such as `UEAgent.ClaudeCode`); it accepts that name as well as `test_name`.

## 2.1.1 - 2026-10-20

A closer review of the 5.7 build, with new tests on both engines. Most of what it found was on 5.8 as well.

### Added

- The documentation site has a home page, a getting-started page and a tool explorer that searches every tool by
  name or by what it does and filters them by domain, by what a call does to the project and by whether
  Play-in-Editor refuses it. New pages cover answers and refusals, settings, a glossary, security and privacy, the
  changelog and contributing. In the reference, each tool shows its annotations and whether PIE refuses it, and a
  tool's name links to its entry wherever the docs mention it. Each page has its own description and link preview,
  and the site publishes `llms.txt` and the tool catalog as JSON.

### Fixed

- Stopping Play-in-Editor closed the editor after `create_widget` had made a widget in the PIE world. The call's
  undo step kept the PIE game instance and the widget, and the engine's check for leaked worlds failed on Stop. A
  call's undo step that holds objects of the running PIE session is no longer kept; what the call did stays.
  `end_transaction` closes such a transaction without an undo entry (`recorded: false`), and when PIE ends with them
  still in the undo history, the history is reset, as the engine does for its own PIE objects.
- `cancel_transaction` said it rolled the edits back, and left them in place. It now reverts what the transaction
  recorded and reports `rolled_back`. `execute_batch` with `transaction` and `stop_on_error` uses it when an item
  fails, so the items that ran before are reverted too; `transaction_rolled_back` says so.
- `reparent_widget` moved a widget into itself and saved the tree with a cycle. A new parent that is the widget or
  one of its descendants is now refused, and nothing changes.
- `duplicate_widget` answered success while the copy was lost: the next compile renamed it `TRASH_<name>_0`, and
  the reply said `duplicated: false`. The copy now gets its name after the Blueprint registers it, and a copy that
  is not in the tree is an error.
- `fire_mass_signal` with an `entity_handle` that names no live entity: index 0 closed the editor, and any other
  dead handle answered success. Both are now refused, and nothing is signalled.
- `read_data_table_from_package_file` raised an engine ensure on every call: it loaded the file for a diff outside
  `/Temp/`. It now reads a throwaway copy under `Saved/Diff`, as the editor does for a source-control diff, and deletes
  it afterwards.
- The descriptions of `import_font_file` and `set_audio_section_properties` say what each engine does.

## 2.1.0 - 2026-10-20

UEAgent runs on Unreal Engine 5.7 as well as 5.8: one source tree, and a precompiled zip for each engine.

### Added

- **Unreal Engine 5.7 support.** Where 5.8 added or renamed an API, the 5.7 build uses the 5.7 equivalent, so the
  tools behave the same on both engines. Each release ships `UEAgent-<version>-UE5.7-Win64.zip` next to the 5.8 zip.
  Both are built and tested separately: 2528 checks on 5.8, and 2490 on 5.7.
- A few things need 5.8, because 5.7 has no API for them. On 5.7 they answer an error that says so and change nothing:
  - `apply_adaptive_remesh`;
  - `add_field_node` with `node_type` RotatedRadialVector;
  - `add_chooser_column` with `column_type` Name or OutputName;
  - `set_modulation_parameter_settings` with `clamp_to_normalized_range`;
  - `set_audio_section_properties` with `play_until_finished`;
  - on USD stages, writing a path expression (`set_usd_attribute_value`) or an integer list op
    (`set_usd_prim_metadata`). On 5.7, whose USD is 25.08, writing such a value closes the editor; reading one
    works.

### Fixed

- On 5.7, `set_usd_prim_metadata` replacing a held dictionary (such as `customData`) closed the editor. The write now
  runs in USD's allocator scope.

## 2.0.2 - 2026-10-20

Tools that do the same kind of job now say which one to pick, and about forty tools stop reporting success for
work they skipped or only half did.

### Changed

- 113 descriptions say when to use the tool instead of its generic sibling, and when the generic one is the better
  pick. This covers the generic property tools (`get_properties`, `inspect_object`, `get_actor_properties_by_class`,
  `get_component_properties`, `set_properties`, `set_component_property`), `spawn_actor`, `spawn_blueprint_actor`,
  `add_component_to_actor`, `add_component_to_blueprint`, and the typed `get_/set_<type>_properties`, `spawn_*` and
  `add_*_component` tools.
- The `initialize` instructions add a short guide to choosing among similar tools.
- `spawn_niagara_component` places a real `ANiagaraActor`, the actor the editor places when a Niagara System is
  dragged into the level, with one undo step; `save_level` keeps it. It used to create a transient component
  owned by the level's WorldSettings: nothing was saved, and `actor_label` renamed the WorldSettings.
- `get_audio_component_properties` searches every audio component, not only each actor's first one, and takes an
  optional `actor_name` for a component name that several actors share.
- `get_light_properties` reads `light_intensity_units` (a unit name, on point, spot and rect lights) and
  `light_lighting_channel_mask` off the light; both were fixed values. `light_min_roughness` is gone (the engine
  property is deprecated), and the falloff keys appear only on point and spot lights.

### Fixed

- **Partial writes.** These tools validate every input before the first write; a refused call leaves the asset or
  actor unchanged: `set_foliage_type_properties`, `set_landscape_grass_type_properties`,
  `set_reflection_capture_properties`, `set_scene_capture_2d_properties`, `set_sound_attenuation_properties`,
  `set_sound_concurrency_properties`, `set_sound_wave_properties`, `set_pose_search_schema_properties` and
  `set_pcg_node_properties`.
- **Input that was skipped without an error is refused:**
  - an array of the wrong length in `set_exponential_height_fog_properties`, `set_sky_atmosphere_properties`,
    `set_volumetric_cloud_properties`, `set_sky_light_properties`, `set_widget_slot_properties`,
    `set_box_slot_properties`, `set_grid_slot_properties`, `add_spline_component` and `set_spline_points`;
  - a path that does not load in `set_static_mesh_properties`, `spawn_decal_actor` and
    `add_instanced_static_mesh_component`;
  - a key that names no field in the sound, pose search and PCG setters, whose `applied_keys` listed it as applied;
  - a `count` that `spawn_mass_entities` would ignore.
- **Text read only in part.** A value given as text is refused when the property's parser cannot read all of it. The
  number parser took "abc" as 0 and "12abc" as 12, and the call answered success. This covers `set_properties`,
  `set_component_property` and the other tools that share the JSON importer, plus `set_mass_trait_property`,
  `set_data_asset_property`, `set_anim_graph_node_property`, `set_project_settings_value`,
  `set_niagara_data_interface_default`, `set_material_expression_property` and the arguments of `call_function`.
  A refused value leaves the property as it was. The JSON importer behind `set_properties`, `set_component_property` and
  `set_blueprint_component_properties` also refuses a JSON string that is not a whole number, a decimal number or a
  bool where one is expected, at any depth of a struct, array or map, instead of writing 0 or false. A tag container
  given as an array refuses an unregistered tag instead of leaving it out.
- The sky light, sky atmosphere and volumetric cloud setters refuse a Static component, whose engine setters change
  nothing; they used to count the fields as applied.
- The StateTree setters (`set_task_property`, `set_condition_property`, `set_consideration_property`,
  `set_evaluator_property`, `set_state_tree_global_task_property`) answer `success: false` with `save_error` when the
  save fails; they answered success with `saved: false`.
- `set_mass_trait_property` is one undo step and sends the change notification.
- `set_physical_material_properties` refreshes the material in the running session, reports `changed` as measured
  (`updated` was always true), refuses a call with no field, and returns its values when the save fails.
- `set_pose_search_schema_properties` measures `changed` (it was true whenever a key was sent).
- `set_sound_wave_properties` sends the change notification, so compression settings rebuild the audio as a
  Details-panel edit does.
- `set_data_asset_property` writes a JSON object or array through the JSON importer; it used to write it as empty
  text.
- `create_procedural_mesh_component` makes the mesh component the root, so `location` applies; it used to leave the
  mesh at the origin.
- `add_motion_warping_component` and `add_gameplay_camera_component` add an instance component that `save_level`
  keeps, attached to the root, with one undo step. A second `UMotionWarpingComponent` name no longer collides with an
  existing object, which could close the editor.
- `set_properties` no longer says it skips gameplay-tag validation: it refuses an unregistered tag, like
  `set_component_property`.

## 2.0.1 - 2026-10-20

A patch release: an Interchange registration that closed the editor is refused, and three other Interchange tools
refuse what they used to accept silently.

### Fixed

- `register_interchange_translator` refuses a class that is not a concrete Interchange translator. It used to register
  any class, such as `/Script/Engine.Actor`, and the next format query (`get_interchange_supported_formats`, or the
  editor's import dialog) failed an engine assertion and closed the editor. The reply adds `already_registered` and
  `supported_formats`.
- `register_interchange_factory` refuses a class that is not a concrete Interchange factory; it used to answer success
  with `registered: false`. It also refuses a factory for an asset class that already has one: the Interchange
  manager keeps the first, so the call used to report success without registering anything. The reply adds
  `asset_class` and `already_registered`.
- `set_interchange_pipeline_stack_default` refuses a stack name that the import path does not have, and lists the ones
  it has; it used to write any name to `DefaultEngine.ini`. It also refuses a read-only `DefaultEngine.ini` before
  changing anything, and reports `previous_stack_name`, `changed` and `config_file`.
- `set_interchange_pipeline_properties` refuses an empty `properties` object, and skips properties that are read-only
  in the editor.
- Clearer descriptions for these four tools, `get_anim_sequence_info` and `remove_trigger`. The example class paths of
  the two registration tools named classes that do not exist.

## 2.0.0 - 2026-10-20

A consolidation release: 1742 tools instead of 2097, with one tool per job and every name verb-first. Old names are
not kept as aliases. [Migrating to 2.0](docs/migrating-to-2.0.md) lists every removed and renamed tool with the call
that replaces it.

### Breaking changes

- **342 tools are folded into a canonical tool.** Each canonical tool gained the parameters and reply fields of the
  tools folded into it, so no capability is lost. Some examples:
  - `delete_asset` takes `expected_class` and replaces the 22 typed deleters (`remove_anim_sequence`,
    `delete_state_tree`, `remove_render_target_2d`…).
  - `add_graph_node` replaces the 11 `add_*_node` tools.
  - `get_undo_state` replaces `can_undo` and `can_redo`; `undo` and `redo` take a count.
  - `call_function` replaces `call_object_method`, `call_library_function` and `call_component_function`.
  - `set_world_gravity` takes the gravity presets of `configure_gravity`.
  - `get_data_table_row` replaces the other row readers.
- **13 tools that could never do what their name said are removed.** Examples: `set_preserve_scale_ratio`,
  `list_mass_signals`, and `build_hlod` and `convert_map_to_world_partition`, which reported a build they never
  started. Two others are now fixed instead:
  `get_ability_tasks` lists the tasks, and `get_component_state_tree_path` returns the path.
- **160 tools are renamed** so each name starts with its verb and spells its words out:
  - domain-first names now lead with the verb (`interchange_import_asset` → `import_interchange_asset`,
    `metasound_add_interface` → `add_metasound_interface`);
  - bare names gain a verb (`batch` → `execute_batch`, `bookmark` → `add_trace_bookmark`, `editor_status` →
    `get_editor_status`);
  - abbreviations are spelled out (`set_bp_variable_default` → `set_blueprint_variable_default`, `add_bt_service` →
    `add_behavior_tree_service`, `get_rvt_info` → `get_runtime_virtual_texture_info`).
- **Calls that used to succeed and now behave differently:**
  - `duplicate_asset` refuses a destination name that is already taken, and a destination outside writable project
    content.
  - `configure_replication` applies only the settings it is given, and refuses a call with none.
  - `undo` and `redo` refuse a count below 1.
  - `remove_behavior_tree_child` without `kind` matches either kind of child.
  - `spawn_box_volume` sets the spatial-loading flag only when it is passed.
  - `list_derived_classes` no longer lists the base class itself.
  - `add_graph_node` with `custom_event` returns an event that already has that name instead of adding a duplicate.
  - `get_graph_nodes` with `node_id` returns the node at `nodes[0]`.
  - `set_skeletal_mesh_section_flags` refuses a call that sets no flag.
  - `create_modulation_generator` refuses an unknown waveform instead of falling back to Sine.
  - Several tools that used to accept bad values silently now refuse them: an out-of-range `mass_scale`, a blend-space
    axis whose minimum is not below its maximum, and an unknown collision shape.

### Fixed

- `list_cvars` with an empty filter lists every console variable instead of none.
- `find_free_input_key` returns the key's name in `name`, with its display name in `display_name`.
- `get_material_parameters` reports each parameter's effective value with an `overridden` flag; it used to report only
  overrides.
- `list_input_types` returns the value types it promised.
- `create_blend_space` writes every axis setting it accepts.
- `import_texture_file` honours `replace_existing: false`.
- `create_gameplay_effect_asset` creates the asset at `package_path/name`; it used to save the package at the folder
  itself, so the path it reported did not exist.
- `create_material_variant` and `create_material_instance` report the overrides they apply, and no longer write an
  override for a parameter the parent material does not have.
- Mass entity counts read 0 instead of -1 on a world that has not created an entity yet, and the spawn and despawn
  deltas are no longer one too high there.
- `add_blueprint_function` with `override=true` on an event returns the existing event node when called again, instead
  of adding a duplicate at 0,0.

## 1.2.10 - 2026-10-19

- Compiling a Widget Blueprint no longer raises the engine's "widget was added but did not get a GUID" ensure: before
  `compile_blueprint` or a widget tool compiles one, any widget or animation of its tree that has no variable GUID
  (one a script put there, for instance) is registered as the designer registers a new widget.

## 1.2.9 - 2026-10-19

- USD integer list ops (`inactiveIds` and other int, uint, int64 and uint64 list ops) read and write as JSON lists of
  numbers, a `pathExpression[]` array reads as an array of strings, and a path expression (or an array of them) is
  written from its text, an unparsable one refused with USD's parse error. They go through a new small module,
  UEAgentUsdSdk, built against the USD SDK the way the engine's own USD modules are.
- The double-slash guard no longer refuses a USD path expression such as `/World//Mesh` in the `value` that
  `set_usd_attribute_value` and `set_usd_prim_metadata` write; every other argument, including those of a `batch`
  item, is still checked.

## 1.2.8 - 2026-10-19

- A name created inside an asset no longer kills the editor when the asset's path and the name are long together: a
  component, widget, graph or state takes the asset's object path plus the name as its own object path, and the
  editor builds an Unreal name from it. A call whose asset path plus its longest other name argument passes 863
  characters is refused before it runs, naming both.
- Nested name fields written in camelCase (`newName`, `assetPath`) are checked like the snake_case ones.

## 1.2.7 - 2026-10-19

- A malformed vector is refused instead of read as zeros: 123 location, rotation, scale, center and color-style
  parameters of 85 tools take exactly their 2 or 3 finite numbers (a rotation also its `{pitch, yaw, roll}`
  object), and anything else -- another length, a string, a `null` in a `batch` item -- is refused before the
  tool runs. A color
  array (`set_anim_curve_color`, `set_niagara_component_color`, `set_niagara_module_input`) must be 3 or 4
  numbers.
- Names stop at 959 characters, leaving room for the prefixes and suffixes tools add before they build an Unreal
  name, and the limit now also applies to name fields nested inside objects (`bulk_rename_assets` rows,
  `build_blueprint_graph` nodes).
- An asset path is checked as the engine names it: the object path (package, a dot, the asset name) plus room for
  the objects created inside the asset must fit in an Unreal name, so an object path of at most 863 characters
  is accepted (less for a long asset name). The editor builds a name from every object it records while it
  creates an asset, so a package name under the limit could still kill it. 37 tools that join a folder and a
  name, or add a suffix (`_T`, `_Font`, `_Sub`), check the joined path before the engine builds it, a World
  Partition map includes its external actor packages, and copies and renames also measure the source asset's
  deepest object.
- USD dictionaries (`customData`, `assetInfo`) and list ops (`apiSchemas`, references, payloads) read as JSON,
  path expressions read as text, and `set_usd_prim_metadata` writes vectors, arrays, dictionaries and list ops;
  one reply's values share a size budget so it stays inline.
- `get_mesh_open_border_loops` reports `ambiguous_topology` for real (a bowtie vertex, or a boundary the engine
  could not close) and counts the open spans it used to drop, in `open_border_spans`.

## 1.2.6 - 2026-10-19

- A name of 1024 characters or more no longer kills the editor: Unreal's names hold at most 1023, and any
  string argument that becomes one (actor, asset and property names, content paths, tags, keys: 3634 parameters)
  is refused before the tool runs, as is a `batch` item's command name and a package path that only the joined
  pieces make too long. Also refused before they could crash: a widget name already held by another object in a
  Widget Blueprint's tree (`add_list_view`, `add_tile_view`, `add_tree_view`, `create_common_ui_stack`).
- Maps are saved as maps: a map package (`create_world_partition_map`, `set_data_layer_initial_runtime_state`,
  the StateTree component-override tools) goes through the editor's own map save, as a `.umap` with its
  external actor packages, instead of a stray `.uasset`.
- USD vectors, quaternions, matrices and arrays are read and written as JSON arrays; reading a large array stops
  at 600 numbers (fewer long strings) and says `length` and `truncated`, so the reply stays inline.
- `lod_index` chooses the geometry in the `get_mesh_*` static mesh queries and `copy_static_mesh_to_dynamic_mesh`
  (a LOD the mesh lacks is refused); the UV mapping tools read LOD 0 instead of a hi-res source.
- A call that changes nothing saves nothing and leaves no undo step, now also in the Sequencer setters, the
  StateTree, Smart Object, Niagara emitter and system setters, the MVVM list views and view models, EQS scoring,
  river widths and `scale_mesh_uvs`.
- The asset removers (`remove_anim_*`, `remove_blend_space`, the render target, pose search, subtitles, trigger
  and volume removers, `delete_state_tree`, `delete_material_function`, `delete_meta_sound` and more) refuse an
  asset of another type and answer a failed delete as a failure; a missing asset is still a success.
- 23 more replies said `saved: true` without a save; they say `saved: false`.
- 79 parameters of 70 tools that the tools cannot do without are published as required, and 14 parameters have
  their real JSON type (arrays, numbers); the catalog generator now also reads `HasField` guards and follows
  template helper calls.
- Niagara: light and decal renderers belong to their emitter, the property setters check every field before
  writing any, `add_niagara_simulation_stage` applies `iteration_count`, and a number given as a string or a
  bool is refused instead of read as 0.
- Values that were wrong: `add_weighted_value_keyframe` and the audio channel keys landed at display frames
  instead of seconds, and the weighted key went to the first float track whatever `property_name` said;
  `set_river_width_depth_at_point` did not update the spline; `set_water_body_properties` did not update the water
  mesh or landscape; a convex or k-DOP collision call with a bad value left a duplicated mesh behind.
- Changed: `set_viewport_view_mode` accepts every view mode that needs no extra setup and refuses the others with
  the reason, and `get_viewport_state` names them all; `create_metasound_source`, `run_eqs_query`,
  `set_eqs_test_scoring`, `bind_widget_to_viewmodel` and `enable_plugin` refuse an unknown name instead of
  falling back to a default; `delete_meta_sound` deletes only MetaSounds; another class under a widget or view
  model name is refused; `configure_post_processing` documents that Low equals Disabled.

## 1.2.5 - 2026-10-19

- More calls that killed the editor are refused before anything runs: an empty key in `set_string_table_entry`,
  an `input_key` before the first spline point in `set_river_width_depth_at_point` and
  `set_water_body_properties`, a static mesh with no source model in the `get_mesh_*` queries and
  `copy_static_mesh_to_dynamic_mesh`, a name held by another class in `create_material_instance_dynamic`, a
  link that would make a loop in `connect_sound_cue_nodes`, an empty renderer slot in `remove_niagara_renderer`,
  and USD tokens and type names of 1024 characters or more.
- Parameters that could not be left out now can: 27 parameters of 17 tools were published as required although
  the handler needs them only in some cases. `add_graph_node` demanded all of `event_name`, `function_name`,
  `target_class`, `variable_name`, `struct_type`, `enum_path`, `dispatcher` and `macro_graph_name` for any node;
  the others are in `overlap_scene`, `diff_data_tables`, `delete_render_job`, `list_states`,
  `set_component_parameter_override`, the static mesh collision tools (`dest_path`), two Niagara tools,
  `set_water_body_properties` (`input_key`), `get_blackboard_data` (`actor_name`), the landscape grass and
  foliage tools, and `set_spawn_ownership`, whose `sequence_path` is now an alias of `sequence_name` and takes a
  path.
- A failure is no longer answered as a success: an attach the engine refused, a link that did not take, a
  camera rig built with errors, a skeletal mesh LOD bake refused in Play-in-Editor, a view model that was not
  assigned, a USD attribute or metadata value USD refused, a MetaSound value of the wrong type, a light the
  engine would not change, a failed weld or polygroup paint, a removal that did not delete, and the save of
  about 20 Niagara tools, which was ignored.
- `saved: true` without a save is gone: the create tools that find their asset already there answer
  `saved: false` and save nothing, as do the other calls that change nothing.
- Undo and the dirty flag: the water, decal, light, EQS, Smart Object and Niagara emitter setters record the
  object before they write it, so the change is one undo step and the level or asset is marked for saving.
  Setters that write several values check them all first, so a refusal leaves nothing half-written.
- Values that were wrong: USD float, half, unsigned, 64-bit, token and asset values read back as 0 or null and
  could not be written; an audio section's start offset was converted at the display rate instead of the tick
  resolution; view mode names did not round-trip; `set_viewport_fov` was lost on the next camera reset;
  `get_material_graph_info` named most node inputs None; the blackboard listings left out inherited keys; the
  `get_mesh_*` queries reported a LOD they had not read; `configure_post_processing` set four console variables
  that UE 5.8 does not have and reported them on; `set_anim_transition_rule_from_comparison` failed on float
  variables and could leave a half-built rule; `end_behavior_on_actor` always said `ended: false`, and stopped
  every behavior when its class did not resolve; `link_media_texture_to_player` never saved the link;
  `create_material_instance_dynamic` handed out instances the next garbage collection could free; and
  `run_asset_action_utility` ran actions on the class default object, which the editor never does.
- Changed: `set_decal_sort_order` requires `sort_order` (a missing one wrote 0); `configure_post_processing`
  drops `anti_aliasing_enabled`, `global_illumination_enabled` and `color_grading_enabled`, which no 5.8 console
  variable backs, and reports each variable it sets as read back; `set_section_blend_type` refuses a blend type
  the section does not support; `add_list_view` reports `list_view_class` as `UListView`, like its siblings.
- 40 more integer parameters are checked against their range before the call runs.
- 22 more short tool descriptions are rewritten from the handlers' code.

## 1.2.4 - 2026-10-18

- Dynamic mesh edits can be undone: the 38 tools that edit a DynamicMeshActor's mesh (booleans, remeshes,
  normals, UVs, material IDs, transforms, appends, triangle deletes...) are one undo step each, and redo
  applies the edit again. The engine does not record a dynamic mesh's geometry in a transaction, so before
  only the actor was recorded and Ctrl+Z reverted an earlier step instead. An edit that changes nothing adds
  no undo step, and a failed one leaves the mesh as it was.
- A call that changes nothing leaves no undo step and keeps the redo history, also in
  `add_anim_bone_track` and `set_anim_bone_track_keys`, whose engine controller records a change whatever it
  writes.
- `add_attribute_to_set` and `create_attribute_set_asset` refuse a Play-in-Editor session, a read-only root
  and a `.uasset` read-only on disk before they touch anything, and a failed save of `add_attribute_to_set`
  takes the attribute out again.
- A failed `add_rigvm_link` leaves the package's dirty flag as it was when the graph is unchanged.
- `add_chooser_column_to_table` places a column as the Chooser editor does: filters before outputs, outputs
  before a trailing Randomize column.
- Answers that were wrong: `delete_triangle_from_mesh` and `delete_selected_triangles_from_mesh` reported the
  triangle ID space instead of the triangle count, `compact_mesh` always said `compacted: false`, and
  `add_anim_transform_curve` answered success if the engine refused its keys.

## 1.2.3 - 2026-10-18

- A number outside the integer range a tool reads it into is refused before the tool runs, in every tool
  and inside `batch`: the engine could not read it, and the tool went on with its default (a
  `max_results` of 3000000000 became 1000). The catalog gives each of the 292 parameters read as an
  integer its range (`intRange`).
- A valid no-op succeeds without saving in the animation tools that still saved one: `add_anim_bone_track`
  and `set_anim_bone_track_keys` (compared through the data model's content hash),
  `add_anim_transform_curve`, `add_pose_to_pose_asset`, `collapse_montage_segments`,
  `sort_montage_segments` and `refresh_anim_montage_cache`, which is undoable now.
  `add_anim_transform_curve` no longer resets the sequence's sampling rate and per-platform overrides.
- `set_anim_number_of_frames` also refuses a count that is not whole at a per-platform sampling rate, which
  the engine `check()`s when it compresses for that platform.
- Nothing is left half-written: a GameplayEffect, ability or cue setter whose save fails undoes its edit
  (a `.uasset` read-only on disk is refused before it), `add_rigvm_link` leaves the graph as it was when
  the link fails, and `set_camera_node_parameters` writes all of its properties or none (a value it could
  not parse used to be written as 0 or false).
- `remove_gameplay_effect_component` no longer writes the removed component back into the saved asset.
- `add_chooser_column_to_table` keeps a Randomize column last, as the Chooser editor does.
- `add_camera_component` turns on the `bOverride_` flag of each `post_process_settings` value it sets (a
  value without it has no effect), and refuses a key that is not a post-process setting. The camera's
  visualization components are created as instance components.
- The MPCI tools reach the Play-in-Editor world (`world_label` `pie`, `server`, `client`, `pie:N` or the
  PIE world's package name; a PIE world shares the editor world's object name), and every reply says which
  world it reached. `inspect_subsystem_instance` and `list_local_player_subsystems` read the PIE game
  instance and local player, through a new optional `world` parameter.
- `get_lighting_quality` reads the editor world and counts every light component of an actor, sky lights
  included; `find_nearest_ray_intersection_with_mesh` refuses a ray direction that cannot be normalized;
  `get_component_properties` reported `Unknown` for an instance component's creation method.

## 1.2.2 - 2026-10-15

- More calls that killed or hung the editor are refused before they touch anything:
  `copy_dynamic_mesh_to_static_mesh` with `lod_index` 8 or more (a negative one silently overwrote LOD 0),
  a huge `section_index` on the procedural mesh tools or `element_index` on
  `set_procedural_mesh_material`, `create_procedural_grid_mesh` with `num_x * num_y` past 1,000,000
  vertices, a huge `option_index` on the EQS tools, and `duplicate_anim_sequence` onto an existing asset
  (the engine destroyed the live object and built the copy in its memory; it now refuses, as
  `duplicate_mpc` does). A section or option index can be at most the current count, which appends one,
  and a number outside int32 is an error instead of silently becoming the default.
- The Sequencer tools that take `sequence_path` or its alias `sequence_name` accept either: ten of them
  published both as required, so a call with one was refused before it reached the tool
  (`add_shot_track`, `add_subsequence_track`, `add_camera_cut_section`, `get_sequence_track_count` and six
  more).
- A valid no-op succeeds without saving: the IK Rig and retargeter tools and the setters and add or remove
  tools of animation assets saved on a no-op, so during Play-in-Editor or under a read-only root a no-op
  failed; they now answer the flag false and `saved: false`, and leave the asset untouched. The create tools
  said `saved: true` for an asset that already existed.
- `create_anim_montage` and `add_montage_segment` added a second, empty `DefaultSlot` track (the engine's
  `IsValidSlot` is false for an empty track), and `add_montage_slot` added one on every call.
- Answers that were wrong: `is_bvh_valid_for_mesh` always answered false; `reimport_anim_sequence`,
  `rename_pose_in_pose_asset` and `set_pose_asset_base_pose` answered success when the engine refused;
  `set_ik_solver_bones` for a solver type with no start bone; `set_anim_number_of_frames` tripped an engine
  ensure on a count that is not whole at the sampling rate; `create_chooser_table` mapped an unknown
  `result_type` to Object; `add_subsequence_track` put its section on a cinematic shot track;
  `get_timeline_info`, `get_sequence_master_tracks` and `get_sequence_track_count` left out the camera cut
  track (the last two every binding track too); `get_niagara_data_interfaces` reported the object name
  where the other tools take the user parameter name.
- Undoable now: `connect_ik_goal_to_solver`, `set_retargeter_op_settings`, `set_blendspace_properties` and
  `set_blendspace_interpolation`. Every saving tool of animation assets reports `save_error`.

## 1.2.1 - 2026-10-15

- Calls that killed the editor are refused before they touch anything: a negative `section_index` on
  the procedural mesh tools, `remap_material_ids` with `compact: true` on a mesh whose material IDs
  reach past its material list, a negative `option_index` on `add_eqs_test` and `add_eqs_generator`,
  `add_spring_arm` and `add_camera_component` with the name of an existing component (they now take
  a free name), `set_anim_frame_rate` with an fps that rounds to 0, `move_ik_solver_in_stack` with
  `to_index` equal to the solver count, and `add_skeletal_mesh_socket` copying to the skeleton of a
  mesh without one.
- A failed save fails the call, with `save_error`, in the Sequencer tools that save a sequence, the
  animation sequence tools (`set_anim_frame_rate`, `set_anim_number_of_frames`,
  `duplicate_anim_sequence`, the remove and curve tools), the IK rig and retargeter tools, the
  Gameplay Cameras tools and the Chooser tools.
- Tools that answered success for nothing now say what happened. `set_anim_curve_keys` on a transform
  curve wrote nothing; `add_anim_bone_track` with an unknown bone replaced the root track;
  `generate_mesh_uvs` deleted every UV channel above the one it wrote; `apply_uniform_remesh` could
  not use `uv_preserving` smoothing and ignored `preserve_sharp_edges` and `auto_compact` set to
  false; the dynamic mesh boolean, normals, UV, material ID and transform tools and the render target
  draws measure what they did (an identity transform succeeds with `applied: false`);
  `add_metasound_graph_output` with an existing name reset its default and
  `add_metasound_graph_input` dropped it; `add_mass_trait`, `add_widget_to_blueprint` and
  `remove_string_table_entry` said added, saved or removed for nothing; `set_mid_scalar_param`,
  `set_mid_vector_param`, `set_mid_texture_param` and `copy_mid_params_from_source` accepted unknown
  parameters; `set_actor_material` accepted any slot; `set_anim_frame_rate` and
  `set_anim_number_of_frames` read back the wrong value and accepted a rate the engine refused;
  `set_anim_bone_track_keys` wrote an unknown bone's keys to the root track; `copy_mesh_uv_channel`,
  `repack_mesh_uvs`, `clear_render_target`, `export_render_target` and the behavior tree, level
  sequence and widget animation stop tools measure what they did; `add_niagara_data_interface` added
  a second parameter next to one of another class, and `remove_niagara_data_interface` also removed
  user parameters that are not data interfaces; `set_usd_prim_specifier` applied an unknown value as
  Def; and the geometry collection and Interchange pipeline tools report a failed save.
- Documented no-ops that answered failure now succeed: `remove_marked_frame`, `clear_marked_frames`,
  `add_sequence_folder`, `remove_sequence_folder` and `add_notify_track` on what is already there.
- Edits that were lost or half written: the Niagara data interface tools never dirtied or saved the
  system; the `set_game_mode_*` setters never dirtied a Blueprint GameMode; the gameplay effect and
  cue setters edited the class defaults and then had the save refused during Play-in-Editor (they
  refuse first); `create_level_sequence` shifted the keys of an existing sequence and accepted a rate
  below 1; `create_audio_bus` and `create_sound_source_bus` reset an existing asset's settings.
- Undoable now: the smart object slot tools, `add_eqs_test`, `add_spring_arm`,
  `add_camera_component`, `set_camera_asset_director`, `add_camera_node_child`,
  `set_control_bus_mix_stage_value`, `remove_niagara_data_interface`, `remove_anim_sync_marker`, the IK
  solver, goal, bone and retarget pose setters, and the Chooser tools. `remove_chooser_row` now saves,
  as `remove_chooser_column` does.
- Also fixed: `setup_foot_ik` binds the legs, `add_subsequence_track` refuses a sequence that would
  contain itself, `remove_widget` reaches the widgets `create_widget` makes in Play-in-Editor (new
  optional `target_world`), `add_chooser_column_to_table` adds a second column of the same type,
  `create_editable_skeletal_mesh` takes `/Game` and plugin paths, `define_usd_prim` refuses an unknown
  specifier, `get_sequence_tracks` lists the camera cut track, `create_sound_source_bus` refuses a
  negative duration, and a new audio bus is Stereo as documented.
- Schemas: `interp_mode` of `set_anim_curve_interp_mode` and `rotation` of `rotate_dynamic_mesh` are
  required, as the tools already demanded; `duration_seconds` of `set_gameplay_effect_duration` is
  optional (only `HasDuration` needs it); the six tag lists of
  `set_gameplay_effect_component_target_tag_requirements` are arrays.

## 1.2.0 - 2026-10-15

- A Claude Code plugin, `ueagent`, installed from this repository
  (`/plugin install ueagent --marketplace CarlxsMG/UEAgent`): `skill-builder` turns an editor
  workflow into a new skill, and `blueprint-actor`, `project-audit` and `level-lighting` are skills
  made with it.
- `Tools/catalog_server.py` serves the tool list over stdio without the editor, the same list the
  editor serves, so that MCP directories such as Glama can list the tools.
- The 408 tool definitions that said the least were rewritten from their code: every description now
  says what the tool reads or changes, what it returns and its side effects, and every parameter says
  what it takes. About 60 of them described something the code does not do, and now match it. No
  tool, parameter, type or accepted value changed.
- Fixed, from reading the code behind those definitions:
  - `reimport_anim_sequence` passed `true` as the source file index, so it reimported source 1 and
    could open dialogs; it now reimports the first source, automated.
  - `validate_anim_state_machine` and `get_anim_state_machine_info` counted transitions as states and
    `transition_count` was always 0, so every machine of two or more nodes got the "no transitions"
    warning. States, conduits and transitions are now counted apart.
  - `list_usd_prims` ignored `recursive`. With `recursive: true` it now lists the whole subtree; its
    default is now false, which lists the direct children as before.
  - `create_attribute_set_asset` and `add_attribute_to_set` saved without compiling and wrote each
    default as a bare number the attribute struct cannot read, so every default stayed 0, and they
    counted a name the class already had as added. They now compile, the compiled default is
    `default_value`, an existing name is reported apart, and the result is read back from the
    compiled class.
  - `set_tree_parameter` failed on text parameters; it sets them now.
  - `remove_tree_binding` always failed, saying UE 5.8 has no API to remove a binding; it removes it.
  - `configure_ai_sight_radius` ignored `lose_sight_radius`.
  - `list_engine_ini_sections` asked GConfig for `Engine.ini`, which it does not resolve, so it found
    no sections; it reads the INI as `get_engine_ini_value` does and says whether it was `found`.
  - `create_modulation_parameter` also accepts the engine spellings `LPFFrequency` and
    `HPFFrequency`, which its error message listed but the code refused.
- Schemas that now say what the code requires: `system_path` on 69 Niagara tools, `state_name` on 28
  StateTree tools, `value` on six StateTree tools and `set_meta_sound_node_property` (any JSON),
  `warmup_time`, `local_space`, `screen_size`, and `emitter_name` and `renderer_index` of
  `set_niagara_decal_renderer_material` are required; `transition_index` of `get_condition_info`,
  `default_value` of `set_chooser_column_default` and `variety_index` of
  `set_landscape_grass_type_properties` are optional; and the parameters read through helpers have
  their real types (`vector` and `color` arrays, scale and offset ranges, material function input
  props, post process volume numbers). `set_mesh_uvs_from_projection` lists `polygroup_layer`.
- In an alias chain, the catalog keeps `required` on the first spelling the annotation documents. The
  `data_table` alias of three DataTable tools is documented, and `set_attach_section_rules` requires
  `sequence_name`, its documented spelling, instead of `sequence_path`.
- 27 tools whose reply did not match what the call did now answer with what happened. Failures that
  answered success: `delete_asset` and `delete_level_sequence` fail when the file stays on disk (it
  brings the asset back on restart); the Chaos cut, fracture and cluster tools fail when they add
  nothing, and count the pieces they add (they reported the index of the first one); the tools that
  save fail when the save fails (`create_geometry_collection`, `fracture_geometry_collection`,
  `cluster_geometry_collection`, `map_input_action`, `add_mapping_to_context`,
  `set_meta_sound_node_property`); `configure_plugin_setting`, `set_soundfield_effect_settings` and the
  two Interchange resets fail when nothing was written; `export_assets` and `migrate_assets` measure
  what they wrote, asset by asset. Calls that find the work already done now succeed instead of
  failing: removing a bus or input that is not there, and mapping a key that is already mapped (which
  no longer appends a duplicate). The GAS `create_*` tools say `created: false` for a Blueprint that
  already existed and refuse one of another class at that path.
- 15 more Input and Soundfield tools stop answering success for a failure or a no-op: the Enhanced
  Input tools that edit an InputAction or a mapping context fail when the save fails (the two creates
  also answered with no `success` at all), `remove_input_trigger` and `remove_input_modifier` now
  save (they only marked the context dirty), `set_input_action_flags` with no flag is an error,
  removing a mapping that is not there succeeds without saving, and the runtime key remaps fail when
  the engine refuses them. `create_soundfield_submix`, `add_soundfield_effect_to_submix` and
  `remove_soundfield_effect` state their outcome, and fail when no soundfield effect class is loaded.
- `add_input_trigger` on the InputAction itself is reachable from the tool list: its schema required
  a context and a key, which that form takes neither of. Its `trigger_type`, and the `modifier_type`
  of `add_input_modifier`, are required in the schema instead of being refused by the handler, and a
  key with no context is refused rather than read as the action.
- A call that passes only the other spelling of a required parameter reaches the tool, which accepts
  it: the catalog marks each other spelling of an alias chain `aliasOf` the required one, and the
  server counts any of them, as it does for the dispatcher's aliases. `export_data_table_as_json`
  with only `data_table` was refused with "missing required parameter 'table_path'". That covers 81
  required parameters of 53 tools: the schema no longer lists them as required, and a call with no
  spelling of one is refused naming all of them.
- `codegen_command_catalog.py --check` fails on any difference between the catalog and what `--write`
  would write: it compared only the parameters' names, types, `required` and `aliasOf`, so a
  description or `@returns` edited without `--write` passed with the old text, and the tool reference
  rendered from it passed too. It also fails on a `@returns` that goes on below its line or is given
  twice, because the parser keeps one line and the last `@returns`. Nineteen tools had lost part of
  their returns that way, among them `frame_timing`, `stop_trace`, `capture_pie_state`,
  `spawn_box_volume` and the dry run of `consolidate_assets`; their returns are whole again and match
  the code.
- Every tool publishes MCP annotations: `readOnlyHint`, `destructiveHint`, `idempotentHint` and
  `openWorldHint`. They are derived from the code each tool runs and from its verb
  (`Tools/tool_hints.py`), so a reader that saves, compiles or writes a file is not read-only: 640
  tools are read-only, 403 additive, 1054 destructive, and only `execute_python` and
  `execute_python_file` reach outside the editor. A client can now tell `get_blueprint_info` from
  `delete_asset` without reading the prose.
- Every tool's description ends with what it answers (`Returns: { ... }`), in `tools/list` and in
  `describe_tool`: the catalog had the return shape of 2093 tools, and no client saw it.
- The 125 tool definitions an external review graded lowest were rewritten from their code: what each
  tool does, its side effects, what a wrong input does and which sibling tool to use instead. Several
  said what the code does not do and now match it, among them `get_ability_activation_info` (it reads
  only the asset tags), `set_anim_curve_keys` (it takes `[time, value]` arrays), `setup_foot_ik` (it
  binds no bone) and the `binding_name_or_guid` of 17 Sequencer tools (a GUID, never a name). No
  tool, parameter, type or accepted value changed.

## 1.1.0 - 2026-10-14

- Documentation: architecture, FAQ, examples, and a Privacy section in the README, all on a website
  with search (carlxsmg.github.io/UEAgent). Questions go to GitHub Discussions.
- A logo, and the plugin's icon in the editor's Plugins window.
- Every tool call is one undo step, named after the tool: Ctrl+Z reverts a call, and a `batch` as a
  whole. `mcp.UndoStepPerCall 0` turns it off.
- An **Activity** panel (status bar > MCP > Activity) lists the last 200 tool calls with their duration
  and outcome; `mcp.activity` prints them to the log.
- `Tools/smoke_test.py` checks a running server end to end over HTTP, and with `--launch` starts a
  headless editor to run the checks that edit the level too.
- `initialize` gives every agent short instructions (readback verdicts, refusals, `batch`), in the
  full tool list too.
- Fixed: the undo tools read the editor's undo buffer backwards. `get_undo_state` swapped the undo
  and redo counts, `get_transaction_history` reported every entry as undone, and the labels of
  `can_undo`, `can_redo` and `get_undo_state` came back empty.
- `Tools/package_release.py` builds and self-tests the release archives, and RELEASING.md describes
  a release. The CI also checks the documentation's links and lints `Tools/`.

## 1.0.0 - 2026-10-14

First public release.

- An MCP server inside the Unreal Editor (Streamable HTTP on 127.0.0.1:55561), with more than 2,000
  tools in 55 domains: see the [tool reference](docs/tools/README.md).
- A contract around every call: preconditions refuse the calls known to crash or freeze the editor,
  and readback re-reads the state after each call.
- Several agents can share one editor.
- One-click connection for Claude Code from the editor's status bar.
- A compact tool list for clients that cap how many tools a server may list: `find_tools`,
  `describe_tool` and `call_tool` reach the whole catalog (`?tools=compact` in the URL, or
  `UEAGENT_TOOLS=compact`).
- Read Only Content Roots: content no tool may save, rename, move or delete.
- Released under the MIT License.
