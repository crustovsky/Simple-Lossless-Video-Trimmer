# Final hand-test checklist (pre-tag)

One full pass of this list on a real recording (plus the noted synthetic
cases) is the gate for tagging a release and flipping the repo public.
Automated coverage (ctest, CI, export e2e) already guards the logic; this
list is only what needs human eyes and hands.

## Setup

- [ ] Fresh build from a clean clone (`cmake -B build -G Ninja && cmake
      --build build`), tests green.
- [ ] Static tarball from a `workflow_dispatch` run of release.yml:
      unpack somewhere, runs, plays video, bundled ffmpeg wins over PATH.

## Load

- [ ] Startup with no argument: open dialog appears, cancel leaves an
      idle window (toolbar disabled, keys inert), Ctrl+O works after.
- [ ] Load an hour-plus recording: loading modal shows, UI stays live,
      cancel mid-scan works, window title updates on success.
- [ ] Ctrl+O with unsaved edits: discard-changes modal; cancel keeps
      the current session intact.
- [ ] Closing the window with unsaved edits: Save / Discard / Cancel
      prompt; Cancel keeps the session, Save writes the sidecar and
      quits, a clean session quits without asking. Also mid-export:
      the export cancels, then the prompt appears.
- [ ] A VFR file shows the [VFR] indicator and the load warning.
- [ ] An unsupported-codec file (e.g. VP9/Opus) loads and previews fine
      (parity with the Python app; only TS-carriable codecs export), and
      exporting it fails loudly with a message naming the codec.

## Playback and keys

- [ ] Space, K, J/L shuttle ramp (1x-2x-4x-8x, K/Space reset).
- [ ] F1 / the Help button toggle the shortcut reference; it stays
      usable while editing.
- [ ] Arrows frame-step both ways; Shift+arrows jump 1s; Home/End.
- [ ] G skip-gaps: hops gaps during forward play, reverse shuttle hops
      backwards, pauses when running out of kept material.

## Timeline

- [ ] Ruler scrub: exact seek on press, smooth keyframe seeks while
      dragging, exact re-land on release; playhead tracks the mouse even
      when the video lags.
- [ ] Clip-bar click: selects the segment under the cursor and jumps
      the playhead there; an edge click only grabs the edge.
- [ ] Edge-drag trim: 6px hit zone, own-side preference at a shared
      boundary, clamps at neighbors, whole drag undoes as one step,
      playhead parks on the trimmed boundary.
- [ ] Editing keys (S, Del, Ctrl+Z) do nothing while a scrub or edge
      drag is held.
- [ ] Zoom: +/- and scroll centred on cursor, \ fits, extreme zoom-in
      still scrubs frame-accurately.
- [ ] Waveform appears after background extraction; delete the .peaks
      file, reload, it regenerates; truncate/corrupt it, reload, it
      regenerates silently.

## Editing and sidecar

- [ ] S razor splits without discarding; I/O move in/out and reject
      (status message) outside the valid range; Del deletes, Shift+Del
      cancels; undo/redo across a mixed edit session behaves.
- [ ] Dirty marker in the title tracks edits and clears on Ctrl+S.
- [ ] Sidecar cross-check: save here, open in the Python app; save
      there, open here.

## Export

- [ ] Ctrl+E merged: suggested `<stem>_trimmed<ext>`, extension appended
      if missing, refuses the source as target. Typing a bare name whose
      extended form already exists asks before overwriting.
- [ ] A `.ts` or `.mpg` recording loads with the red "can't be cut
      frame-exactly, remux first" status and export refuses it.
- [ ] An mkv with a subtitle track loads with the "keeps video and
      audio only" status and exports.
- [ ] `ctest` passes including `export_e2e` (frame-by-frame content
      check of real exports); on a real recording, spot-check a cut
      against the picture, not just the frame count.
- [ ] Ctrl+Shift+E separate: folder picker, overwrite-confirmation modal
      when files exist.
- [ ] Progress modal counts frames and labels parts; cancel mid-export
      kills ffmpeg and leaves no output files and no .part temps.
- [ ] Exports decode clean (`ffmpeg -v error -i FILE -f null -`) and play
      in mpv; cut points land frame-exact against the timeline.
- [ ] One open-GOP HEVC source (if available): exports via whole-segment
      re-encode, splices clean.
- [ ] One rotated phone clip (if available): orientation survives export.

## HiDPI / Wayland (Hyprland)

- [ ] Correct UI scale and crisp fonts on the scale-2 monitor and on a
      scale-1 monitor; drag the window between them, scale follows.
- [ ] No compositor "app frozen" warning while any file dialog is open.
- [ ] Desktop icon and app id resolve after `cmake --install` (dock,
      alt-tab, .desktop launcher).

## Release steps (after the list above is green)

1. CI green on the tagged commit.
2. `git tag vX.Y.Z && git push origin vX.Y.Z`; release.yml publishes the
   static tarball on the GitHub Release.
3. Download the release tarball, test on a machine without dev packages.
4. Flip the repo public (the source-tarball URL the PKGBUILD pins does
   not exist while the repo is private).
5. Pin `sha256sums` in packaging/PKGBUILD from the public source
   tarball, `makepkg` (clean chroot if devtools available), commit;
   submit the PKGBUILD to the AUR.
6. Point the Python repo's README here and archive it once parity holds.
