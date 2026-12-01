# Filmstrip multi-photo selection

Merged as PR #115 (`8845e77`). Selection is transient and independent of the
photograph open in the editor. [Move to Trash](FILMSTRIP_TRASH.md), batch export
and grade application use the selected paths.

## Interactions and visible changes

- Plain click selects only that photograph after `finishUiEdits` / `openPath`
  succeeds. Retry / Discard / Cancel retains the existing save policy. Cancelled
  departure or failed opening preserves the previous selection, anchor and photo.
  The clicked path is captured before opening: if reading its current sidecar
  changes its mark and hides it under the active filter, it is still selected.
- Command-click on macOS, Control-click on Windows/Linux, toggles selection and
  sets the anchor to the clicked path, including when deselecting it.
- Shift-click replaces selection with the inclusive range from the anchor in
  visible filmstrip order. Both mark and RAW/Compressed filters apply. A hidden
  or missing anchor starts at the clicked photograph. Command+Shift/Control+Shift
  adds that range instead; a missing anchor adds the clicked photograph.
- Command+A / Control+A replaces selection with all visible photographs and
  sets the anchor to the first visible path, or clears it when none are visible.
  It runs only with filmstrip window focus and no active widget or text input.
  Graph/List and text shortcuts retain their existing ownership. Only focused,
  unmodified Delete and Backspace request the confirmed [Trash operation](FILMSTRIP_TRASH.md),
  including hidden selections.
- Selected thumbnail frames use the existing theme's HeaderActive colour. An
  independent Text-colour outline identifies the open photograph, which can
  be selected or unselected. The toolbar, thumbnail dimensions, filters and
  P/U/R/? indicators retain their existing layout.

Filters hide selected photographs without removing them from selection. Marking
does not change selection, including when the new mark hides the photograph.
Explicit replacing actions (plain click, ordinary Shift-click and Select All)
replace hidden selections too. Protected/Unknown sidecars do not prevent selection.

Changing to a different folder clears selection after departure succeeds. Folder
auto-opening keeps its existing behaviour and does not establish a batch selection.
Refreshing or reopening the same canonical folder retains paths still present;
removed paths and an absent anchor are pruned. A directly opened photograph has
no additional selection workflow. File-dialog/drop opening retains its existing
document behaviour and does not implicitly replace batch selection.

## Apply a grade to selected photographs

Right-click in the Filmstrip and choose **Paste Full Grade to Selected** or
**Apply Preset to Selected…**. For a preset already selected in the **Preset
Panel**, use **Apply Preset to Selected** there. The confirmation shows the
total selected and the number hidden by the current filters. The captured
selection is processed in Filmstrip order. The open photo participates only
when selected. The selection, anchor, filters and open photo stay in place.
Cancel leaves all grades and sidecars as they were. The actions are disabled
during export.

Each operation replaces the complete grade, including the graph, parameters,
enabled states, Strength, Mask connections, node positions and RAW working and
Output colour settings. Source-only grades are valid. Each destination retains
its own photo metadata, including its mark. The workflow accepts a copied full
grade or a saved preset. Batch Append and node fragments are outside its scope.
The ordinary Paste, Replace and Append commands still operate on the editor.

For unopened photos, RawNode updates each sidecar atomically without decoding
the image or running its processors. The editor's Undo command only affects
its open photo. For a selected open photo, RawNode finishes active edits,
applies the grade through the editor, records ordinary per-photo history and
saves immediately. If history recording fails, Undo and Redo pause and the
result shows a warning. Saving proceeds independently. If the save fails, the
editor keeps the live grade and any recorded Undo step. Resolve the file problem
and use **Save Grade** to retry, or use Undo if available.

A clean result appears in the application status. A failure or history warning
opens a result dialog with the affected path and reason. Missing photos and
protected sidecars are refused. Other destinations continue, and the result
counts successful saves and failures independently of history warnings.
Successful saves remain in place if another destination fails.

## Design and regression evidence

`App::filmstripSelection` is a set of existing entry paths, and
`App::filmstripAnchor` is one path. `filmstripIndex` still identifies the open
document. Small selection helpers in Filmstrip use only those identities and
`filmstripEntryVisible`, without filesystem reads, sidecar writes, edit completion,
render requests or thumbnail invalidation. Refresh prunes against its existing
scan; folder opening clears only after successful departure. No selection service,
focus registry, persistent state or export/deletion execution is added.

Acceptance expectations come from the requested Finder-style interactions:
explicit path sets for ordinary, shrinking, additive and filtered ranges;
unchanged document/grade/history/gesture/runtime demand and sidecar bytes for
modifier selection; success-only plain selection; and independent selected/open
appearance. The existing `PhotoDocumentTests` ImGui fixture exercises production
mouse/keyboard paths with both macOS and other-platform modifier configurations.
It also checks protected selection, real failed decode/save with Cancel/Retry/
Discard, folder refresh/removal/switching, marking, Graph/List focus and continued
node deletion, native text Select All, and all eight existing themes. Existing
toolbar geometry tests continue across widths, heights and framebuffer scales.
Targeted review regressions cover external mark changes during real opening,
additive hidden/missing-anchor fallback, anchor updates on deselection, a
first-visible Select All anchor distinct from the previous anchor, and focused
filmstrip widget/text capture, including the frame text input deactivates.
Filmstrip Delete/Backspace checks retain a selected, deletable node as well as
the photograph selection.

## Selection colours and completed PR #115 native checks

The owner reports that PR #115's native macOS checks below were completed and
directs retaining the existing theme-based selection colours: HeaderActive for
selected frames and Text for the open-photo outline. No styling change is part
of the Trash milestone. This is owner-reported native evidence, separate from
headless vertex checks and CI. The original visual observation remains useful
context for future reviews:

The open-photo outline can obscure much of the selected frame at 1x, particularly
with small theme padding. Existing vertex checks prove both shapes are drawn;
they do not establish their final visible separation. Styling and hover behaviour
are unchanged by the targeted correction. Compare open only, selected only and
both states, hovered and idle, during the native checks below before choosing a
styling adjustment. No new styling system or thumbnail-size change is introduced.

## Required native macOS checks

Historical PR #115 checklist, completed per the owner's milestone instructions.
New Trash checks are tracked separately in [FILMSTRIP_TRASH.md](FILMSTRIP_TRASH.md).

1. In docked, floating, narrow and Retina filmstrips, verify selected frames and
   open-photo outlines independently, including both states on the same image,
   across themes, especially at 1x with small padding. Compare hovered and idle
   states. Confirm the one-row toolbar and visible P/U/R/? footers.
2. Exercise plain, Command, Shift, Command+Shift and Command+A with both filters,
   hidden anchors, reverse/shrinking ranges and selected photographs hidden by
   marking. Modifier selection must leave the editor/preview/active grade alone.
3. Verify Command+A affects only Filmstrip focus; text fields, processor search,
   Graph and List retain their shortcuts. Verify Control-click keeps native
   macOS behaviour. Graph/List Delete/Backspace still deletes only nodes;
   At the PR #115 baseline Filmstrip Delete/Backspace had no photo action; the
   subsequent Trash milestone adds only its focused, confirmed action.
4. With an unwritable outgoing sidecar, exercise the native Retry / Discard /
   Cancel dialog during plain clicks and folder switching. Cancel and failed
   image decode must retain the document and prior selection. Select protected
   photographs without opening or changing their sidecars. With Pick filtering,
   change an unopened photograph's sidecar mark to Reject externally without
   refreshing; a successful plain click must select it even as its thumbnail hides.
5. Refresh after removing a selected image, switch folders, and restart. Check
   stale selections are pruned, folder switches clear them and nothing persists.
