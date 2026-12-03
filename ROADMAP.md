# RawNode Roadmap

This roadmap is intentionally staged so major architectural assumptions are proven before more complex features are added.

## Current foundation

The original backend-neutral architecture work is now in place:

- generic processor/node model;
- generic parameters;
- graph-native photo sidecars with independent grade and metadata sections;
- native processors;
- CTL backend;
- shared colour architecture based on `ColorEncoding`;
- native CST with separate gamut and transfer-function controls;
- RAW working gamut + transfer function;
- explicit Output gamut + transfer function;
- stable persisted choice IDs;
- third-party RGB ICC input converted through Little CMS into Linear Rec.2020;
- Linux CI and extracted self-tests;
- node copy / paste;
- full-grade copy / paste;
- unified `.rawnode.json` grade presets and graph-native clipboard transfers;
- global `preferences.json` and ImGui `layout.ini`; folder workspace persistence
  is retired.

The current codebase is a clean base for feature development. New work should return to small, focused PRs.

## Near-term execution priorities (November 2026)

### Suggested implementation order

1. [Minimal Application Settings UI](#application-settings) for the preset and CTL directories (implemented).
2. [Preset Panel](#preset-panel) using the existing preset format and Replace/Append operations (implemented).
3. [Default preset selection and automatic application](#default-grade-preset)
   through Settings and grade replacement (implemented).
4. [Configurable commands and input bindings](#configurable-commands-and-input-bindings) (implemented).
5. [Multi-photo grade/preset application](#multi-photo-grade-and-preset-application)
   using Filmstrip selection and existing grade persistence (implemented).
6. [CTL completion](#ctl-completion).
7. [DCTL development](#dctl-compatibility).
8. [Resume practical Step 8 masking](#masks-and-local-adjustments).
9. [Performance and responsiveness checkpoint](#performance-and-responsiveness-checkpoint).
10. [Step 9 whole-codebase audit](#step-9--comprehensive-readability-simplicity-and-architecture-audit-planned).

### Hard dependencies

Default preset selection and configurable command bindings require
the Settings UI. The Preset Panel depends on the preset root stored in Settings and
existing preset operations. CTL discovery depends on the stored CTL scripts
directory. Multi-photo application builds on the merged Filmstrip selection
and grade persistence. Further Step 8 masking is temporarily paused through
CTL completion and DCTL development.

The agreed Step 8 exit gate is Step 9's mandatory feature entry condition.
After the gate, run the bounded performance checkpoint immediately before the
audit. Other planned features can proceed independently of Step 9, including
[detachable panels](#detachable-ui-panels--multi-monitor-support),
[LUT/CLF](#lut-and-clf-processors), [DCTL](#dctl-compatibility) and
[advanced input systems](#advanced-input-systems).

### Recently merged milestones

- **Optional integer JPEG XL DNG decoding** (#111), OFF by default. See the
  [support, validation and rollout record](docs/JPEG_XL_DNG.md).
- **Graph View enable/bypass** (#113), [in-editor Pick/Unmarked/Reject](#pick--reject-workflow)
  (#114) and [Filmstrip multi-photo selection](docs/FILMSTRIP_SELECTION.md) (#115).
- **Native Move to Trash** on macOS/Linux (#116) and Windows (#122). See the
  [shared workflow and platform validation](docs/FILMSTRIP_TRASH.md).
- **Shared atomic persistence and Windows x64 support** (#118–#120), with
  [native desktop validation for JPEG XL OFF](docs/WINDOWS_VALIDATION.md).
- **Sequential batch export** (#124) for [current and selected photographs](#batch--workspace-export).
- **Versioned portable release packaging** (#126) for Apple Silicon, Intel macOS
  and Windows x64. See the [archive matrix](README.md#download-rawnode).
- **RawNode application rename** (#127) across macOS, Windows and Linux.

**Deferred:** Multiple-node selection in Graph/List View is low priority.
It is distinct from the filmstrip multi-photo selection needed for batch
export; do not build group node editing without an identified workflow.

## Current architecture/stabilisation sequence

The original eight-step architecture migration is in progress at Step 8; Steps
1–7 are complete. Step 9 (D055) is a separately numbered code-quality milestone,
not a new renderer/graph architecture migration step. Step 4 (renderer
ownership encapsulation) landed in PR #45 after
independent review, sanitizer/stress validation and routine macOS validation.

The full post-Step-4 stabilisation gate is complete:

1. OpenFX host multithread lifetime correction (#48);
2. behaviour-preserving readability/source organisation (#50), independently
   reviewed and validated on macOS;
3. the whole-architecture checkpoint against RawNode's product goals and the
   pinned vkdt reference.

Codex and Claude independently found the direction sound for the next stage;
no further broad refactor is justified before the next stage. Immediate
follow-ups #53 (source-only sidecars) and #54 (mutation-completion ordering
regression) are complete. Remaining findings in `docs/ARCHITECTURE_AUDIT.md`
are non-blocking follow-ups.

- **Step 5 — complete:** the first mask/graph product contract is settled and
  independently reviewed; see `docs/STEP5_GRAPH_CONTRACT.md`.
- **Step 6 — complete and independently reviewed:** explicit topology and one
  sequential requested-endpoint DAG evaluator, merged in PR #58
  (`6294a034d30168063e2aa92e984a51666f56ca22`).
- **Step 7 — complete:** PRs 1–5 merged as #63, #65, #66, #68 and #69
  (final merge `69572b265075cc44cc9b06ee52ad1c803263f345`). Graph-native sidecars,
  unified presets, shared clipboard serialization, independent grade/photo
  metadata, optional node layout, checked atomic writes and global preferences
  are implemented; folder workspace persistence is retired.
- **Post-Step-7 correction gate — complete:** Copy Node ownership/capture,
  parameter-edit preview scheduling, graph traversal depth and PNG colour
  metadata/ICC placement are corrected and independently reviewed.
- **Graph View UI milestone (between Steps 7 and 8; D047), merged:**
  PR #79 added the dockable List/Graph foundation, PR #80 the contextual
  Inspector/workspace, PR #82 the focused wiring/deletion interactions, and
  PR #87 (PR 2C) contextual Add Processor placement. Any unrecorded native
  validation remains tracked separately.
- **Step 8 — temporarily paused through CTL completion and DCTL development:**
  practical non-AI masking workflows under the Step 5 and Step 8 contracts. TIFF and EXR format
  correctness and JPEG encoder UB remain independently tracked follow-ups.
  Correct TIFF photometric and extra-channel handling before introducing
  external TIFF Mask inputs.

The completed stabilisation tasks are not extra migration steps.

Detailed persistence behaviour is in `docs/PROJECT_CONTEXT.md` under
"Persistence direction". The near-term priorities above cover the independent
photography workflow milestones.

Post-Step-6 code quality, CI, verification and milestone readability follow-ups
are tracked in `docs/PROJECT_CONTEXT.md` under "Quality and verification roadmap".
The focused Step 7 design checkpoint and implementation are complete; outstanding
manual platform checks remain tracked separately and are not passing results.

## Completed editing workflow milestone

RawNode now supports node/fragment and complete-grade copy/paste through the
shared graph-native codec, plus one **Save Preset** action for complete grades in
`.rawnode.json`, including Source-only and branched grades. **Replace** applies
the graph and RAW/Output colours; **Append** inserts an ordinary linear incoming
grade at a validated main-spine point while retaining unrelated destination
branches and colours. Fragment capture and attachment eligibility are separate.
See `SIDECAR.md` and `docs/STEP7_PERSISTENCE_DESIGN.md` for exact semantics.

The former linear `PersistChain` transfers and `.rawnodepreset` files are
historical; live legacy transfer readers are retired without migration or deletion.

## Application Settings

**File → Settings…** opens a floating window with native folder pickers for
the preset root and the CTL scripts directory. Both are optional and use the
existing [`preferences.json` system](docs/workspace-format.md). The Preset Panel
uses the configured preset root. Add Processor lists CTL scripts from the
configured directory and its subfolders each time the picker opens.
Both browsers match filename suffixes without regard to ASCII case and skip
symbolic-link entries found within their configured directories.

Keyboard bindings are stored alongside the default preset in global preferences.
Add controls for global RAW/Output defaults and relevant export/UI preferences
in later work. Add configurable DCTL and OFX search locations and
backend-specific pages when needed for usable features.

## Preset Panel

**View → Preset Panel** opens a dockable browser for `.rawnode.json` files in the
root configured in **File → Settings…** and its subfolders. The listing updates
on open, on a root change and with **Refresh**. The selection's relative path
stays visible beside the apply controls. Select a file, then apply it
with **Replace Grade** or **Append**. These actions use the existing grade
operations, including the linear incoming-graph requirement for Append.
**Edit → Presets** still opens the native file chooser for presets elsewhere.

## Default grade preset

**Implemented.** In [Application Settings](#application-settings), choose
**None** or a preset from the configured root and its subfolders. Changing or
clearing the root clears the default. An eligible photograph opens with the
preset's complete grade and colour settings.
Opening precedence is **saved grade → configured default preset → global
RAW/Output defaults**, following the [saved-grade and protected-sidecar rules](docs/PROJECT_CONTEXT.md#saved-grades-and-default-presets).
Folder scanning and thumbnail generation create no sidecars. Successfully opening
a photograph for editing establishes and persists its grade (D050). Metadata-only
updates to unopened photos create no grades. A saved Source-only grade takes
precedence. Changing the selected default never alters saved grades. If the
default fails to load or reconstruct, opening stops and the selection stays
available in Settings for correction.

## Multi-photo grade and preset application

**Implemented.** The Filmstrip context menu applies a copied full grade or preset
to the selected photographs. The Preset Panel can apply its selected preset
to the same destinations. Both use complete replacement and existing grade
persistence. See the [workflow and Undo limits](docs/FILMSTRIP_SELECTION.md#apply-a-grade-to-selected-photographs).

## CTL completion

Independent Codex and Claude audits of the same merged baseline found the
existing processor architecture sound. Complete the milestone within that
architecture in this sequence.

1. Scalar correctness and persistence ([PR #140](https://github.com/ryancara/RawNode/pull/140), merged).
2. Cancellation and diagnostics, including retained reasons for unavailable
   processors and useful runtime errors ([PR #141](https://github.com/ryancara/RawNode/pull/141), merged).
3. Shared JSON parser reuse, consolidated ART metadata parsing, and CTL
   implementation simplifications supported by the audit evidence.
4. Deterministic module imports and processor discovery.
5. Shared Inspector numeric precision and tooltip improvements.
6. ART hue/saturation support.
7. Declared ART colour-space information without automatic conversions.
8. Complete [shared SDR colour management](#shared-sdr-colour-management).
9. Practical standard CTL interoperability and final compatibility validation.
10. Run the [focused CTL performance investigation](#ctl-performance-investigation)
    before closing the milestone and beginning DCTL.

Closely related work packages may share a draft PR when independently
reviewable. Each PR includes proportionate tests and independent Claude review
before owner approval to merge.

ART curve parameters, spatial guides and pipettes are deferred to separate
milestones. Keep RawNode BSD-licensed with explicit colour management. Exclude
GPL-derived ART and BaseGrade implementation code.

### CTL performance investigation

OpenDRT remains slow at 1080p after the cancellation improvements. Benchmark
OpenDRT and other representative CTL scripts after the remaining CTL
compatibility work and shared SDR colour management. Measure preview latency,
full-resolution export throughput, processor construction overhead and thread
scaling.

Investigate multithreaded per-pixel execution first. Examine ART's per-thread
CTL function calls and whether RawNode's existing OpenMP infrastructure could
support the approach. Verify numerical equivalence, cancellation behaviour
and preview/export render ownership. Recommend the smallest implementation
supported by the measurements for a separate owner decision. LUT baking,
interpreter caching and additional scheduling infrastructure remain deferred
pending evidence. The broader [performance and responsiveness checkpoint](#performance-and-responsiveness-checkpoint)
still precedes Step 9.

## Shared SDR colour management

Add ProPhoto RGB and Adobe RGB gamuts, Gamma 1.8, 2.2, 2.4 and 2.6 transfer
functions, and the standard ProPhoto RGB and Adobe RGB transfer functions.

Reuse the shared colour registries, CST implementation and ICC profile
infrastructure. Preserve existing colour encoding identities and numerical
behaviour. PQ and HLG require a separate HDR workflow assessment.

## DCTL compatibility

DCTL development follows CTL completion. DCTL is a separate execution backend
that uses the existing Processor interface, generic parameters, graph,
Inspector, persistence, history and render runtime. Its execution technology
requires separate investigation. Keep each backend's execution code specific to
its own requirements.

Start with basic RGB transforms, common maths and vector types, and UI
parameters such as those declared with `DEFINE_UI_PARAMS`. Texture sampling and
spatial effects are a planned subsequent stage. Includes, LUT access and
broader Resolve compatibility can be evaluated separately.

## LUT and CLF processors

Add first-class colour-transform processors rather than requiring LUTs to be hosted through OFX.

Initial LUT target:

- `.cube` files;
- trilinear / tetrahedral interpolation as appropriate;
- generic node behaviour and graph-native persistence.

CLF should be treated as a richer transform format rather than assumed to be only a LUT, because it may contain matrices, ranges, LUTs, and other operations.

## Pick / reject workflow

The initial in-editor photo-marking slice is merged as #114:

- Pick (Flag) / Reject / Unmarked as minimal optional per-photo sidecar metadata,
  independently of whether the source has a saved processing grade;
- current-photo buttons, visible filmstrip indicators and All / Pick / Unmarked /
  Reject filtering composed with All / RAW / Compressed;
- ordinary single-photo navigation through document opening, with no automatic
  advance after marking. Assignable shortcuts invoke the same document
  action. The initial slice adds no fixed marking bindings.

Keep this folder-based with no catalogue/database or automatic deletion. Step 7's
metadata-only writer preserves complete grades. The initial milestone supports
decisions while editing through the existing browsing and decode paths. Keep
high-volume first-pass culling, including any separate fast-RAW browsing or
decode-skipping pipeline, outside this milestone. Filmstrip selection and
confirmed native Trash are separate merged milestones.
See [marking behaviour and validation](docs/PHOTO_MARKING.md).

## Batch / workspace export

**Merged (#124).**

The unified Export dialog offers Current Photograph and Selected Photographs.
Selected uses the entire Filmstrip selection and reports how many are hidden
by the filters. Current uses a save filename and Selected uses a destination
folder. Both use the existing JPEG/PNG settings and support Skip or Overwrite.

Export runs at full resolution, one photograph at a time under the existing
render runtime. It uses the live grade for the open photograph and the saved
grade for other photographs. A photograph without a grade can export through
Source with the existing RAW and output defaults. Source-only pixels are
converted to the embedded output encoding. Unreadable or protected grades
produce individual failures. The export does not open documents or write
grades. See [D060](docs/DECISIONS.md#d060--sequential-photograph-export).

## Graph / List interface

**UI delivery milestone merged (D047):** the dockable Nodes panel switches
between List and Graph over the same authoritative graph. The visual foundation
(PR #79), contextual workspace (PR #80), connection/deletion UI (PR #82)
and PR 2C contextual placement (#87) are merged. Outstanding platform-specific
validation remains tracked separately.
This is a UI/product milestone, not an additional numbered architecture refactor.
The completed correction gate and deferred image-format issues are tracked in
`docs/PROJECT_CONTEXT.md` under "Quality and verification roadmap".

The editor must have an explicit switch between **Graph View and List View**.
Switching views changes presentation only: both show and edit the same
authoritative document graph, preserve NodeId selection, and produce identical
processing results. Neither view owns a separate copy of topology or render
state.

Step 6 makes the graph authoritative. The List View derives its main Image spine
from explicit topology; moving rows rewrites topology rather than rearranging
node storage. Off-spine nodes must remain accessible, even if arbitrary-DAG List
View presentation stays deliberately simple.

**PR 1 — Visual foundation (merged as #79):**

- draggable nodes with pan/zoom and typed Image/Mask ports and connections;
- shared NodeId selection and the existing parameter inspector;
- List controls retain reorder, enable/disable and deletion;
- node layout positions saved with the editable source document, and restored
  when reopened; Step 7 already stores optional positions separately from
  graph evaluation;
- global List/Graph preference, with transient canvas pan/zoom.

**PR 2A — Contextual Inspector and workspace (merged as #80)**

- Preview owns preview-specific controls, including resolution.
- Nodes owns List/Graph switching and the existing searchable Add Processor picker.
- Inspector shows Source input/RAW settings, processor parameters, Output colour
  and export settings, or a neutral state according to one transient selection.
- A compact top toolbar provides Open Image, Open Folder and Export; File menu
  actions and shortcuts remain available.
- Retire the Left Panel. Default docking is Preview above Nodes, Inspector on
  the right and Filmstrip along the bottom. Persist new arrangements normally
  with preferences.json and layout.ini; historical UI-layout migration is not
  required and configuration files must not be automatically deleted.
- Keep append insertion, grade/sidecar contracts, colour semantics and renderer
  ownership unchanged.

PR 2A implementation and validation are recorded in
[WORKSPACE_INSPECTOR_VALIDATION.md](docs/WORKSPACE_INSPECTOR_VALIDATION.md);
independent review and outstanding platform checks remain separate.

**PR 2B — Visual graph editing (merged as #82)**

- Connect, reconnect and disconnect typed ports; edit document Output connections.
- Delete nodes via Delete/Backspace and context menus.
- Keep context menus limited to Delete Node and input Disconnect. Reuse the
  existing graph commands and deletion behaviour without changing their ownership.
- Add Processor retains PR #80's append-to-document-Output behaviour regardless
  of selection. Selection-aware insertion and Before/After were withdrawn from
  PR 2B by the owner; they require a separate product decision, not an automatic
  move into PR 2C. See D051's superseding scope clarification.

Selection-aware Add Processor is now separately approved under D051, superseding
PR 2B's append-only deferral above. PR #85 implements that connection policy;
PR 2C separately implements the approved visual placement below.

**PR 2C — Graph node placement (merged as #87)**

- Add Processor uses PR #85's selection-aware insertion workflow in both views.
  After successful insertion, place the new processor immediately right of its
  upstream Image predecessor at the same Y (240-unit width plus an 80-unit gap).
- Preserve all existing generated or manually moved coordinates when adding,
  deleting or reconnecting. Overlap is allowed; no collision avoidance or Auto
  Arrange. List additions produce the same layout before Graph View is opened.
- Source remains draggable. Output remains an automatically positioned virtual,
  non-draggable endpoint; it may move as the graph grows and has no saved position.
- Reuse NodeId-keyed positions and sidecar saves. Layout alone neither renders
  nor writes sidecars. Tests cover placement, both views, preservation, overlap,
  refusal and save/reopen; native macOS/Windows checks remain pending in
  [GRAPH_VIEW_VALIDATION.md](docs/GRAPH_VIEW_VALIDATION.md).
- Paste/duplicate placement, contextual navigation, Insert Before/After, Auto
  Arrange and processor-construction changes remain outside this approval.

**Separate future design — Empty nodes and processor assignment**

Deferred, not a prerequisite for PR 2C or the first Step 8 Mask path. NodeId
and graph connections are already separate from processor instances in the
authoritative graph. If intentionally empty pass-through nodes are approved
later, define their identity, operation, interface, persistence and
assign/replace semantics independently from unavailable processors; preserve
compatible connections without adding another graph or storage system by default.

Step 8 delivers the practical non-AI masking workflows under the accepted Step 5
contract. Further compositing and local-adjustment work is evaluated by product
need; the planned Step 9 quality milestone is not another graph migration step.
Completed graph decisions remain binding until explicitly changed with owner
approval, including during Step 9.

Number keys can be assigned to **Select Node by List Position** in Settings.

Graph View enable/bypass (#113) uses the same enabled state, edit/history command
and protections as List View.

Branching, typed Mask endpoints and future mixers use the same graph. The first
user-facing mask workflows remain Step 8, after the visual editor milestone.
Do not build a second graph model, renderer or persistence representation for
Graph View.

## Configurable commands and input bindings

**Implemented in PRs #135–137.** [Application Settings](#application-settings)
lists keyboard bindings by input. It supports conventional shortcuts for
existing actions and ordered sequences for node selection, direct scalar editing,
marking and photograph navigation.

Standalone **Adjust While Held** bindings address one scalar in idle Preview.
Up, Down and vertical scrolling are built into each held binding and share one
gesture and Undo boundary. The [command bindings design](docs/COMMAND_BINDINGS_DESIGN.md)
covers execution, configuration and preferences.

## Advanced input systems

MIDI, OSC / TouchOSC, jog wheels and other hardware controllers are separate
future work. Scripting is a separate future extension.

## RAW architecture refactor

Separate RAW decoding from RAW development behind interfaces.

Evaluate LibRaw, Rawler, and RawSpeed using real criteria:

- format / camera support;
- metadata access;
- image quality;
- performance;
- cross-platform build complexity;
- compressed DNG / JPEG XL support where relevant.

Do not replace LibRaw without a measured benefit. The completed integer JPEG XL
DNG implementation above is distinct from this later broad RAW
architecture evaluation.

## Masks and local adjustments

Radial Mask includes an Invert checkbox (merged as PR #109, default off); see the
[masking contract](docs/STEP8_MASKING_CONTRACT.md#native-radial-mask-geometry).

Coordinate/handle sequence: merged PR #106 (backend-neutral correspondence),
merged PR #107 (OFX bounds/Crop declarations), then merged PR #105 (Radial Mask
handles using published placements). See
[project context](docs/PROJECT_CONTEXT.md#current-development-phase).
Coordinate-aware Mask Overlay alignment is merged as PR #108:
handles and tint share one published-placement resolver, with inverse bilinear
display sampling through Crop and other known Affines. Unknown, conflicting or
absent placement hides tint with an explanation. See
[validation and native checklist](docs/MASK_OVERLAY_VALIDATION.md).
Outward feathering remains a separate product change.

**Step 8 progress before the CTL pause:** PRs #97–#102 are merged, including Inactive bypass, Image Mask/Opacity, native Radial Mask → Exposure and Mask Only inspection. Photo remains the default, and explicit Mask Only inspects the selected typed Mask output through the existing runtime.

**Step 8 approved contract:** [docs/STEP8_MASKING_CONTRACT.md](docs/STEP8_MASKING_CONTRACT.md), D054. Mask generators bypass to Inactive (not white/black), Image/Mask transforms bypass to same-type pass-through, and generic Opacity is available on unary transforms with a defined compatible pass-through. Standalone generators and Mask Combine have no generic Opacity initially. A dedicated binary Combine node ignores inactive operands when enabled, while its own bypass passes through A; keep unavailable distinct from intentionally inactive. Retain one typed scalar Mask graph and no separate scheduler/alpha channel. Implement in focused PRs: evaluator-only Inactive bypass, Image-node Mask/Opacity, Radial->Exposure, preview handles/modes, Combine and modifiers. The precise Combine arithmetic is deferred until Combine implementation. Radial coordinates and inward feather are specified in the contract. Native geometric generators produce typed Mask directly; CTL/future DCTL retain Image output. A future visible persisted Image → Mask node extracts explicit R/G/B/A, with optional later undoable automatic insertion.

**Practical masking core priorities:** Mask Combine, upstream geometry and
Overlay placement through Mask modifiers, a Linear Gradient generator and an
initial Blur modifier. Rectangle, Pen/Bézier, Brush, a dedicated Invert modifier,
and Image-to-Mask/qualifier tools remain candidates for focused follow-ups.
Reusable/grouped masks, advanced compositing and specialised tools are evaluated
separately.

The owner agrees and records the exact [Step 8 exit gate](docs/STEP8_MASKING_CONTRACT.md#step-8-exit-gate-to-be-agreed)
before scheduling the bulk of the remaining slices. The gate defines required
workflows, acceptable limitations and test/native-validation evidence. Continue
focused PRs and proportionate readability reviews during Step 8.

SAM and other AI-generated masks are explicitly **not** Step 8 or Step 9 prerequisites, and no numbered step is reserved for them. Revisit only when a concrete product need justifies their complexity.

## Detachable UI panels / multi-monitor support

**Planned independent UI milestone.** Schedule it separately from the Step 8
masking core and the Step 9 audit.

- Enable Dear ImGui's native multi-viewport functionality so Preview, Nodes,
  Inspector and Filmstrip panels can detach from the main application window,
  move between monitors and dock again.
- Reuse the existing docking, layout persistence and OpenGL rendering systems.
  Keep one shared application state and processing pipeline across all panels
  and windows.
- Prefer a shared cross-platform implementation, with platform-specific
  differences only where necessary. Use Dear ImGui's native window management;
  do not introduce a custom window-management system.
- Declare each additional native macOS window as sRGB. See the
  [presentation contract](docs/ARCHITECTURE.md#colour-semantics).
- Validate window positioning, display scaling, input handling and layout
  restoration across macOS, Linux and Windows. Record native validation of
  detaching, moving between monitors and docking again, including displays
  with different scaling factors and saved layout restoration after restart.

## Performance and responsiveness checkpoint

Profile and make focused corrections whenever a bottleneck materially affects
a current workflow.

After the agreed Step 8 exit gate, run a bounded checkpoint on representative
macOS workloads immediately before the Step 9 baseline. Record measurements
and prioritise findings for the audit. Any optimisations pursue their own
focused approval and validation.

- **Filmstrip refresh observation (PR #114 review):** Claude measured roughly
  410–450 ms to refresh 2,000 graded photo sidecars. Record this as review evidence,
  not a cross-platform performance guarantee; remeasure representative macOS
  folders at this checkpoint before considering optimization. This PR adds no
  background metadata loading or cache infrastructure.
- **RAW load/decode:** Benchmark real macOS DxO PureRAW JPEG XL and conventional
  NEF opening, RAW-working-encoding changes and output preparation. Separate
  Adobe SDK unpack/Stage 2, LibRaw development and RawNode's float RGBA
  conversion from whole-operation latency, memory and thumbnail costs.
- **Prior JPEG XL research (November 2026):** Independent Codex and Claude
  investigations found that advertising more SDK host threads can accelerate
  single-codestream JPEG XL files or files with a compressed tile over 1 MiB.
  When all compressed tiles are at most 1 MiB, the SDK instead selects a
  per-tile path; effective parallelism requires a parallel
  `PerformAreaTask()`, not just a thread-count override. Experimental area-task
  implementations reduced complete loads by approximately 16–21% on a real
  9504×6336 Adobe JPEG XL DNG in a two-core-constrained Linux VM (Codex),
  and by 29–43% on synthetic SDK-style tiled fixtures in a four-core Linux VM
  (Claude). Claude's prototype used `std::thread` workers; Codex reported
  using libjxl's runner, but its adapter source was not independently inspected
  for this roadmap entry. Neither benchmark establishes real PureRAW/macOS
  gains. Before choosing an implementation, inspect actual PureRAW IFD tile
  counts, compressed byte sizes and opcode lists. Existing 64×48 numerical
  fixtures do not exercise the threaded paths. Neither prototype was merged
  or archived in this repository; these findings are the durable research
  record, not a substitute for new platform validation.
- **RawNode conversion:** The existing serial camera-to-working float RGBA
  conversion took approximately one second in those Linux investigations.
  Row-based parallelism could benefit ordinary RAW as well as JPEG XL, but
  no parallel conversion speedup has yet been measured.
- **CTL processor reconstruction:** The CTL audits identified significant
  reconstruction cost for ACES 2.0 processors. Measure it separately from
  pixel execution during representative Undo/Redo and batch export. Any
  interpreter cache requires its own evidence and owner approval.
- **Interactive editing:** Profile actual node parameter edits, preview latency,
  CTL/OFX/native processing and repeated graph evaluation separately from RAW
  loading. Do not assume decoder optimisations improve slider responsiveness.
- **Decision gate:** Prefer representative user-visible improvements and the
  least justified complexity. Require numerical/colour equivalence, sensible
  thread and memory behaviour, and independent concurrency review. Approve
  only focused, separately validated PRs. Do not introduce speculative
  schedulers, caches or broad optimisation infrastructure; any such proposal
  needs its own evidence and explicit owner approval.

## Step 9 — Comprehensive readability, simplicity and architecture audit (planned)

Begin after the agreed **Step 8 exit gate** for practical non-AI masking is met
and use the immediately preceding performance checkpoint to inform the baseline.
The Step 8 gate is the sole feature entry condition. This separately numbered
**whole-codebase** quality milestone replaces the narrow post-first-Mask review
under [D055](docs/DECISIONS.md#d055--step-9-whole-codebase-readability-simplicity-and-architecture-audit).
The audit covers architecture, readability, correctness and maintainability.
Preserve correctness, colour accuracy, user-data integrity and concurrency
guarantees throughout.

**Canonical Step 9 programme:**

1. **Baseline:** Identify behavioural contracts and record full self-tests, colour/reference-image and persistence coverage, existing platform/build/CI results, warnings, known gaps, and useful representative performance/memory measurements. Incorporate relevant open items from the quality checklist in `docs/PROJECT_CONTEXT.md` instead of duplicating or silently closing them.
2. **Independent subsystem audits:** For **each** subsystem, Codex and Claude independently inspect source and existing tests **before comparing findings**; the owner reconciles disagreements. Coverage includes at least App/AppState composition and startup/shutdown/lifetime; RAW decode and image I/O; colour management; native, CTL and OFX processors and platform/Metal adapters; graph and Mask evaluation; render runtime, scheduling, concurrency and display; document state/history, sidecars/persistence and export; filmstrip/thumbnails and UI/workspace; build/CI/dependencies and test infrastructure. Assess clarity, naming, boundaries, ownership, error paths, duplication and cognitive load.
   - **Shared JSON parser organisation.** Persistence and CTL metadata both use
     `persist_json` in `src/persist/Json.h` and `src/persist/Json.cpp`. Assess
     whether a neutral shared utility location and namespace would clarify the
     dependency boundary and reflect the parser's general-purpose role. Preserve
     its implementation and strict validation semantics in one shared parser.
3. **Architectural alternatives:** Independently assess the implications of each material finding and viable simpler designs, then compare with owner involvement. Consult real ART/vkdt implementations where relevant, not as templates. Preserve existing choices when evidence favours them; do not reject improvements merely because the current architecture is established.
4. **Agreed implementation:** Record and prioritise material findings. Step 9 authorises **proposing** substantial rewrites and architectural changes, not implementing them without agreement. **Every** change still requires a focused PR, independent review and tests; significant architectural, behavioural or persistence changes require explicit owner approval of their scope and intended effects (D055). Protect existing user data, correctness and concurrency invariants; intentional departures need documented migration/validation. Do not introduce speculative caches, ROI, parallelism or new abstractions as incidental cleanups.
5. **Whole-application closure:** Re-review cross-subsystem integration, tests, platform behaviour, documentation and human-developer onboarding. Close each material finding through a verified fix or an explicitly justified deferral. Completion requires evidence, not merely reading files, running a formatter or meeting an arbitrary deadline.

**Findings record:** At Step 9 kickoff, create a dedicated `docs/STEP9_AUDIT.md` (modelled on `docs/ARCHITECTURE_AUDIT.md`) for per-subsystem observations, evidence, severity, alternatives, owner decisions, PR links and dispositions. Keep `docs/PROJECT_CONTEXT.md` as the brief milestone/status tracker, not a running audit changelog. The existing quality checklist remains authoritative for independent outstanding work, including items deferred beyond Step 9.

`docs/DECISIONS.md` D055 records owner approval; `docs/CODE_STYLE.md`, `AGENTS.md` and `CLAUDE.md` remain continuously applicable, including **during** Step 9.

## Completed architecture milestones

### Generic processing core

The original OFX-specific representation was refactored into a generic processor/node model.

Mixed backends now share the same chain, parameter, persistence, UI, and render seams.

### Generic parameters

OFX, native and CTL processors expose controls through the common parameter abstraction.

### Sidecar V2 — historical, superseded by Step 7

V2 established backend-neutral identity and opaque parameter preservation, but
encoded serial order. The live editor now uses graph-native `rawnode` version 1
sidecars with explicit connections and endpoints. V1/V2 files are protected
without migration; compatibility helpers remain only for self-tests.

### Native processors

Native Exposure proved the backend-neutral processor path.

Native CST now provides explicit:

- Input Colour Space;
- Input Gamma;
- Output Colour Space;
- Output Gamma.

### CTL

The CTL backend uses the official CTL reference interpreter and supports standard CTL plus the current ART-compatibility layer.

### Colour architecture

Runtime colour state uses one canonical `ColorEncoding { gamut, gamma }` model.

The shared gamut/transfer registries drive RAW, CST, Output, matrix derivation and RawNode-authored ICC profiles.

Arbitrary third-party RGB ICC profiles are transformed with Little CMS instead of being guessed as the nearest RawNode gamut.

## Deferred edge cases

These should be addressed only when a real use case justifies them:

- TIFF/SubIFD CFA RAW detection for RAW files renamed to `.tif`;
- richer unsupported-ICC user warnings;
- unusual LUT-based ICC profiles with extended-range float TIFF data.

## Working rule

Do not start multiple major architectural changes simultaneously.

Prefer small, focused PRs that prove one behaviour or seam at a time so regressions are attributable and changes remain reversible.
