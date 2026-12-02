# Sudokura: desktop evolution and Android release plan

**Sudokura 1.4.2.** The public Android lineage starts at 1.4.0/code 1 and 1.4.1/code 2. Version 1.4.2 uses Android versionCode 3. An internal installation at code 10400 needs a higher code for an in-place update. Store distribution remains deferred. See the [release notes](RELEASE_NOTES_1.4.2.md).


Status (2026-11-04): v1.4.0 implementation, signing and exact-source seven-file release-candidate bundle verified by cross-platform CI. This is a dated acceptance record, not a live publication indicator; see [GitHub Releases](https://github.com/santirodriguez/Sudokura/releases) for current public availability. F-Droid and Google Play are separate distribution channels.
Reviewed: 2026-11-06 (unified-design screenshot/copy amendment; earlier release evidence remains dated).

**Later factual milestone (2026-11-10):** The first public Android release, 1.4.0/code 1, is already available on GitHub. An internal original-signed 1.4.1/code 2 APK was built from the release branch and the maintainer confirmed installing it directly over the public 1.4.0 without uninstalling, with prior saved games retained. Actual 16 KiB ARM64 page-size runtime, complete TalkBack navigation and external store acceptance remain unverified. This dated milestone does not say whether 1.4.1 has since been published; follow [GitHub Releases](https://github.com/santirodriguez/Sudokura/releases) for live availability. Older planning language below remains historical.
Published baseline at the start of v1.4.0 work: `f7e8acb4a2a3fdfed9267d8862e8b30057710d7a` (`main` at the time and published tag `v1.3.9`). This is historical provenance, not a claim about the current release.
Implementation specification: [v1.4.0 blueprint](V1.4.0_BLUEPRINT.md). Completed prototype contract: [v1.3.9 blueprint](V1.3.9_BLUEPRINT.md).
Historical v1.3.8 specification: [v1.3.8 blueprint](V1.3.8_BLUEPRINT.md), originally based on v1.3.7 `483edc8ea3f93698f7781e7fe933a9d996f93fdf`.

## Current acceptance and interpretation

The original roadmap requirements and prototype observations below are retained with their release context. The [November 4 amendment](#release-acceptance-amendment--november-4-2026) supersedes earlier mandatory wording only for full manual TalkBack testing, extended performance measurements and further emulator debugging on the immediate preparation path. These remain unverified. Known crashes, data loss, signer/source/checksum integrity and unusable critical actions are not waived.

The signed production candidate was accepted for gameplay, revised journey/dialog design, Try again, and Save followed by Android force stop/reopening with numbers and notes retained. Production identity is `org.cajapersonal.sudokura`; the direct APK uses the established app-signing certificate. Backup/device transfer remain disabled, and cross-store switching is not promised. The November 4 documentation freeze approved reuse of an older screenshot at that time; the November 6 unified-design decision below supersedes that image selection. Current v1.4.0 copy and screenshots show the new interface; actual merge, tag and publication remain separately authorized and verified events.

## Outcome and constraints

Deliver a publishable Android version no later than v1.5.0, preferably v1.4.0 if device evidence supports it. This is a release horizon, not a date or a promise of store approval. A debug APK alone does not meet it. Keep improving the desktop game throughout the work.

Keep the same repository and C11 engine with SDL2, SDL2_ttf and SDL2_mixer. Retain the shared-engine `android/` host introduced in v1.3.9. Do not fork gameplay, rewrite in another framework, migrate to SDL3 by anticipation, reorganize the source tree wholesale, or build a generic platform framework. A narrow Android host and the platform seams actually exercised by it are sufficient.

Preserve all modes, deterministic generation revision 3, revision-2 reconstruction, puzzle and attempt identity, normal/Daily independence, restart/retry identity, Save/Load/View/Replay/Delete, recovery and deletion receipts, EN/ES/CA, themes, optional audio and offline operation. Classic/Daily must remain neutral about hidden-solution correctness. Android must use the same codecs and tests; this does not imply automatic device-to-device save synchronization.

Keep dependencies, size, CPU, memory and battery costs proportionate to measured benefits. Do not trade safe persistence for lower write counts or change generation identities for speed. No accounts, cloud sync, telemetry, ads, multiplayer, new modes or decorative feature work are needed for this roadmap.

## Minimal useful sequence

The planned sequence is 1.3.8 → 1.3.9 → 1.4.0. If evidence requires further work, proceed through 1.4.1 and subsequent normal patch releases, with 1.5.0 the latest acceptable Android-publicable milestone. Do not jump to 1.5.0 to conceal unfinished work; not every intervening patch number must be used. No dates or branches for future releases are created now.

| Release | Observable desktop benefit | Android progress | Scope, exclusions and dependency | Exit evidence |
|---|---|---|---|---|
| **1.3.8 — comfortable compact play** | Larger usable board in narrow windows; cancellable button clicks; Saved Games navigation without wheel/keyboard; reliable incremental rebuilds | Establish explicit UI action hit targets and press/release ownership on paths that already need them; improve portrait composition without claiming phone readiness | Execute the linked blueprint. No Android build, SDK, new codec, generator change or general platform abstraction. Starts at v1.3.7. | Core/UI/interaction/fit checks, compact and XL visual review, existing package matrix, unchanged data behavior; exact candidate acceptance under the development guidelines |
| **1.3.9 — direct touch and early device proof** | Direct touch on capable desktop hardware, safer gesture cancellation and usable Help/library scrolling; pointer and keyboard retained | First installable Android **debug-only** prototype from the shared engine under android/; actual physical install/gameplay/music/manual Save and normal close/reopen user-accepted | Depends on 1.3.8 interaction identities. Native touch adapter, duplicate-event policy, bounded list gestures and a minimal host. Never claim Android parity, accessible screen-reader controls, production signing or store readiness. | Desktop regression/package acceptance, no known critical crash/data/identity/interaction regression, approved screenshot/copy, auditable debug APK and user-accepted phone functional test round. Unrecorded Android-specific detailed gates below remain **mandatory before public Android release**; the first physical phone test already occurred in v1.3.9. |
| **1.4.0 — shared reliability and Android publicability target** | Robust interruption/resume behavior across screens, generation and audio; readable compact/HiDPI screens and scrolling improvements validated by the prototype | Complete functional parity and distribution candidate, including release APK/AAB preparation, native dependency audit and store-readiness material | Depends on recorded prototype findings, including **all specifically deferred physical proof** from v1.3.9. Close concrete shared lifecycle/UI/resource defects; no unrelated feature bundle. Publish Android here only when every publicability gate passes. | Full cross-platform regression; documented tested-device/installed APK identity, fixed-seed ARM64 original/solution equality, acknowledged-save process death recovery and lifecycle/Back/rotation/cutout coverage, TalkBack audit, measured device performance, verified 16 KiB execution, native dependency/ABI audits, clean-update and signing verification when separately authorized, honest store metadata/privacy/licensing. |
| **1.4.1 onward, ending no later than 1.5.0 — contingency only** | Only actual shared defects or usability gaps identified by testing | Close named publicability blockers; no second architecture | Not preapproved implementation scopes. At each release boundary identify the remaining blockers and update this plan. If remaining work is Android-only and supplies no desktop benefit, keep it within the ongoing useful release rather than inventing a filler desktop release. | Same publicability gates; if quality and the horizon truly conflict, report evidence and seek a decision before changing the horizon or dropping functionality |

Release 1.3.9 was published before v1.4.0 preparation. The v1.4.0 implementation blueprint linked above defines shared modal/recovery improvements, responsive parity, bounded accessibility integration and stable Android distribution preparation. Earlier Android delivery was permitted only after satisfying the same applicable gates. A successful v1.4.0 release closes the Android-publicability objective; it does not require a follow-up release.

## Milestones with different meanings

### Installable prototype — early in 1.3.9

The v1.3.9 arm64-v8a **debug-only** APK was built from a pinned commit and installed on a real phone under a separate prototype identity. The maintainer accepted functional gameplay, music and manual Save followed by ordinary close/reopen. The originally planned **itemized device checklist** below was not fully recorded; its remaining items are **mandatory before any public Android distribution**, not presumed PASSED:

- Launch offline with bundled font, existing artwork and OGGs; optional audio failure remains nonfatal.
- Start Classic, select cells, enter/clear digits and notes, save and reopen the same attempt. Compare a fixed seed/difficulty/revision board with desktop.
- Home/background, screen lock and foreground return cannot consume paused Time Attack time, leave input pressed, render against a suspended surface or continue audible background playback.
- Background checkpoint plus process termination/relaunch restores acknowledged progress. Abrupt termination cannot promise an unsaved latest input; state the existing autosave window and verify recovery.
- Navigation bars/cutouts do not cover gameplay. Back closes the current overlay first, then returns through safe navigation without bypassing save gates.
- Rotate/resize and reopen without changing puzzle identity. Do not assume desktop window-size normalization is suitable for the Android window.
- Collect start latency, input latency, memory, idle/background CPU, package size and generation latency on the tested device. The first prototype is evidence, not an optimization contest.

Stop and address any **known** crash, data loss, identity divergence or unusable critical action before shipping even the desktop-led v1.3.9 release. Do not add optional Android scope to the experimental prototype. The unrecorded checks above remain explicit **hard publicability gates**; the maintainer's broad functional acceptance does not certify them. Secondary limitations are permitted only when recorded and never mistaken for parity.

### Functional parity

Complete every mode/difficulty and Daily, all assistance/edit actions, Undo/Redo, settings, languages, themes, optional audio, Help/About, library exact/legacy views, Replay/Delete/recovery and save-error behavior without requiring a physical keyboard. Verify fixed-seed identity and files across the desktop and Android engines.

Exercise focus/manual/modal/Home/result pause ownership, generation cancellation, renderer reset, low-memory return, process recreation, audio-device changes, interrupted writes, full/unwritable storage, repeated save/load and date rollover. Preserve previous good copies and fail closed on future data. Android's process lifecycle must not depend on receiving desktop SDL_QUIT.

### Publishable Android

Parity is necessary but insufficient. Require:

- Reviewed release build from an exact source commit, stable app ID/versionCode policy, declared min/target SDK and supported ABIs, clean-install and upgrade tests, checksums and native dependency/license inventory.
- Signing and recoverable key custody handled through a separately authorized secure process; no keys or credentials in repository or continuity. A debug signature does not qualify.
- A distributable APK and, if Google Play is selected, a validated AAB and submission-ready listing. Store review/publication is a separate external event; do not describe a pending submission as approved.
- All bundled native libraries checked for 16 KB ELF/page compatibility and ZIP alignment, with execution in a 16 KB environment; not merely a compiler flag on the game's own library.
- Offline behavior with no unnecessary network/storage permissions, truthful data/privacy declarations, applicable distribution licensing, genuine localized screenshots and current support instructions. Store channel choice and public identity must be confirmed before irreversible registration.
- Real-device portrait and landscape/resize checks, system-bar/cutout safety, Android Back, meaningful touch targets, contrast, non-color-only cues, readable text and no blocked essential action.
- Accessibility limitations of an SDL-rendered surface documented honestly. Keyboard focus/contrast alone do not establish TalkBack support. Test TalkBack in the prototype; if useful semantic access requires an Android bridge, evaluate a bounded virtual-node bridge for controls/cells before publicability rather than claiming it already exists. Do not make a toolkit rewrite the default.
- Desktop release validation remains intact. No crash, data-loss, identity or critical interaction regression may be waived to meet the version number.

## Android distribution strategy

**Approved direction (2026-10-28):** Build a dependable public Android release, preferably in v1.4.0 and no later than v1.5.0. The intended distribution channels have different roles:

1. **GitHub Releases + Obtainium — the primary direct channel.** Publish a stable developer-signed, independently installable APK from the exact release tag, with predictable asset naming, SHA-256, build provenance and a monotonically increasing Android version code. Verify that Obtainium can discover the GitHub release and install subsequent signed APK updates without losing saved games. Historical ephemeral debug APKs are not release assets; the v1.4.0 direct APK uses the stable app-signing identity.
2. **F-Droid — planned application for inclusion.** Keep dependencies, native source, licenses and build inputs compatible with F-Droid's free-software and source-build requirements. Prepare accurate metadata and genuine localized screenshots. Apply for review once the app and build recipe meet its rules; acceptance is decided by F-Droid. Evaluate reproducible upstream-signed APK publication if consistent update signatures across channels are desired.
3. **Google Play — optional eventual channel.** If chosen, prepare the Android App Bundle, Play App Signing configuration, store listing, policy declarations and platform-specific verification. The Play Store is not a replacement for the GitHub APK.

**Identity and update safety:** The final ID `org.cajapersonal.sudokura` and separate app-signing/Play-upload roles are established; see [Android signing and recovery](../android/RELEASING.md). Android in-place updates require compatible application IDs and signing certificates; a different F-Droid or Google Play signer can prevent cross-store updates. When configuring Play App Signing, consider a developer-provided app-signing key if shared identity across channels is required. Cross-store switching must be tested with existing saved games, or explicitly documented as unsupported until safe data migration exists. Different signing identities may require a separate installation; uninstalling the old app can delete its locally stored progress, so never promise seamless switching without a verified migration path. Do not rotate release signatures, expose signing credentials, or recommend uninstalling a progress-bearing app simply to change channels.

**Assets and timing:** Use one approved set of real Android screenshots per language/device class for applicable store metadata, with Fastlane metadata as a possible canonical source for F-Droid. Keep the approved desktop screenshot separate. F-Droid inclusion and Google Play registration are **not required before the first safe signed GitHub APK**, and neither listing is claimed to be available today. Actual publishing and signing operations remain separate authorization gates.

References (recheck at launch): [Obtainium](https://github.com/ImranR98/Obtainium) · [F-Droid inclusion](https://f-droid.org/docs/Inclusion_Policy/) · [F-Droid reproducible APKs](https://f-droid.org/docs/Reproducible_Builds/) · [Android signing](https://developer.android.com/studio/publish/app-signing) · [Android App Bundles](https://developer.android.com/guide/app-bundle).

## Technical direction and decision points

### Host and build

Use SDL2's Android host/SDLActivity and a thin Android project referencing existing sources. The v1.3.9 blueprint selects Gradle plus a small CMake native target, supported by the inspected SDL2/add-on source. Retain ndk-build only as a bounded fallback if an actual integration failure demonstrates less maintenance. Do not migrate the desktop Makefile.

Pin compatible SDL2/ttf/mixer, NDK, AGP/Gradle/JDK and source checksums at that milestone. Compile dependencies from inspectable source where practical; no arbitrary prebuilt SDK bundle. Retain only the audio codecs actually needed for the four OGGs. Keep desktop dependency changes separate unless a demonstrated compatibility fix requires them.

v1.3.9 prototype decision: minSdk 28 and arm64-v8a; x86_64 only when needed for emulator validation. This supersedes the tentative minSdk26 hypothesis: inspected Android bionic declares the existing `getrandom` call from API28, avoiding an unnecessary entropy fallback. Final public support remains subject to device evidence. Do not weaken attempt-ID creation. Do not infer Android package identity from another application; `com.santiagorodriguez.sudokura` currently identifies the macOS bundle only.

### Input, viewport and lifecycle

Use one logical coordinate space for rendering and hit-testing. Translate touch once, track one active finger, cancel on screen/layout/lifecycle changes, and avoid processing both finger and synthetic mouse events. Keep mouse right-click and event-local keyboard modifiers intact. Android density-independent touch sizing is distinct from desktop logical pixels: a 36-pixel desktop control is not certified as a 48dp target.

Use the actual inset usable rectangle, density and current window dimensions. Keep desktop saved window bounds out of the Android fullscreen/resize path. Measure the board/control tradeoff on devices; do not shrink all controls to squeeze in desktop rows. The compact layout introduced in 1.3.8 is an incremental foundation, not the final mobile layout.

Handle application lifecycle before screen-specific handlers, including Settings, generation callbacks, startup scans and dialogs. Cancel transient presses, pause timing, checkpoint safely, suspend audio, stop rendering while backgrounded, then rebuild/revalidate resources on foreground. Resume gameplay only under the existing explicit pause semantics. Use existing save policy and atomic I/O, not a parallel Android save implementation.

### Resources and storage

Android packages the redistributable fallback font and loads bundled resources through the shared Android-compatible asset paths; retain SDL RWops-compatible loading. Existing audio probing already uses SDL_RWFromFile; preserve its working desktop lookup order and test asset-relative Android paths. Keep generated artwork shared.

Use SDL's application-private preference location and the existing profile/library codecs. Confirm atomic rename, parent sync, locking and recovery on Android's private filesystem. No shared-storage permission or manual file picker is needed for initial gameplay. Cross-device import/export, cloud backup integration and synchronization are deferred; an Android OS backup policy must be explicit and tested before release so partial profile/library restoration cannot silently resurrect or lose records.

External URLs need an Android-aware opener (such as a bounded SDL_OpenURL path), retaining the allowlist; desktop fork/xdg-open is not an Android strategy.

## Research used for concrete choices

Official references checked on 2026-10-26; revalidate mutable requirements before the Android launch:

- [SDL2 Android integration](https://wiki.libsdl.org/SDL2/README-android): SDLActivity/Gradle host, assets and lifecycle handling.
- [SDL2 touch-to-mouse events](https://wiki.libsdl.org/SDL2/SDL_HINT_TOUCH_MOUSE_EVENTS): synthetic mouse events are enabled by default; missing FINGER handlers alone does not prove touch cannot click.
- [Android 16 KB compatibility](https://developer.android.com/guide/practices/page-sizes): all native dependencies and packaging need validation.
- [Google Play target API requirements](https://support.google.com/googleplay/android-developer/answer/11926878?hl=en): current phone submissions require API 36; this is targetSdk, not minSdk, and must be checked again at launch.
- [Edge-to-edge and insets](https://developer.android.com/develop/ui/views/layout/edge-to-edge): current targets require explicit treatment of system bars.
- [Android accessibility](https://developer.android.com/guide/topics/ui/accessibility/apps): 48dp touch-target recommendation, contrast and semantic accessibility inform device acceptance.

These references support retaining SDL2 with small host seams. They do not prove that the current Sudokura binary runs on Android.

## Historical milestones and current handoff

v1.3.8 is a historical published milestone at `4d2c8dbddbe906e5dd714a2f6691dd2760e98072`. PR #14 merged its compact controls, More panel, pointer cancellation and Saved Games paging. Exact-head CI runs 40406632381/40397978066 and release workflow 40406631994 completed successfully. The public release contains the established desktop artifacts. These observations do not certify Android, physical touch, or independent Windows/macOS hardware acceptance.

Published v1.3.9 introduced native single-owner touch, bounded Help/library drag usable by mouse, and a source-built arm64 debug Android prototype with private storage, lifecycle/Back seams, assets and mobile geometry. The exact-head Android preview and desktop CI/package matrix passed; the maintainer reported successful music, Save/ordinary reopen retaining numbers/notes/progress and generally satisfactory on-device operation, then closed the manual functional test round. This is **user-reported functional prototype acceptance**, not a complete device measurement or itemized test log. Device/OS/API/ABI/density/usable surface/navigation, installed APK digest, ARM64 fixed-seed cross-engine identity execution, acknowledged-save forced process death/recovery, full per-mode lifecycle/Back/rotation/cutout matrix, cold/warm/input/save/CPU/RSS measurements and TalkBack observations remain unrecorded. Under the maintainer-approved bounded 2026-10-28 acceptance amendment, these are **hard requirements before public Android distribution**, not preconditions for the v1.3.9 desktop-led release with a nonpublic debug prototype. No actual 16 KiB Android runtime test, functional parity or public Android signing/distribution is claimed.

A narrow phone cannot fit nine 48dp cells across its width. The prototype must measure and disclose board-cell size/comfort while giving action controls meaningful targets; this is not a blanket accessibility claim. Any paused rotate/enlarge fallback for short surfaces is prototype-only and must be resolved before functional parity/publicability. TalkBack remains an evidence-driven decision before publicability, not an assumed capability or automatic rewrite mandate.

The v1.4.0 distribution plan prioritizes GitHub signed APK/Obtainium first, F-Droid inclusion separately and potentially Google Play later. Production identity, key roles and the disabled backup/transfer policy were established for v1.4.0; the prototype remains a separate installation. Stable-update and cross-store compatibility must not be inferred from a successful prototype installation. The v1.4.0 target and v1.5.0 contingency horizon were the accepted planning constraints.

## Maintenance of this plan

Update only at a meaningful decision, verified prototype, release closure or changed dependency/blocker. Keep release implementation details in their release blueprint; retain this document as the owner of the horizon and milestone gates. Never mark the roadmap complete merely because Phase 0 or v1.3.8 is complete. If a future release promotes this plan to another canonical path/ref, verify that the full current material is retrievable before retiring the old owner.

## v1.4.0 planning handoff and release closure

The v1.4.0 blueprint owns executable scope and acceptance. Phase 0 completion did not establish implementation or Android acceptance; the subsequent implementation and November 4 acceptance amendment are documented there. GitHub APK/Obtainium is the direct channel; F-Droid inclusion is separate, Play optional. Production identity and signed APK are established. Publication is determined by a separately authorized, verified GitHub release, not by this roadmap.

After every actual publication, verify public release/tag/source, CI/packages and remaining Android obligations, then update the transversal roadmap continuity before closing the release-specific workstream. A merged PR, tag or draft alone is not publication.

## Release acceptance amendment — November 4, 2026

The maintainer prioritizes completing v1.4.0 over further exploratory validation. Full manual TalkBack testing, extended device performance measurements and further emulator debugging are deferred from the immediate release-preparation path. Existing semantic/core/UI/package checks remain enabled. Unverified behavior remains explicitly unverified; this amendment does not convert a failed diagnostic into a pass or remove checks for known crashes, data loss, signing identity, source/checksum integrity or unusable critical actions.

The signed production phone candidate was accepted for gameplay, revised journey/dialog design, Try again, and explicit Save followed by Android force stop and reopening with numbers/notes retained. The optional x86_64 16 KB emulator reached play, but its complete run remains unaccepted because of guest/system instability. No production ARM64 16 KB, exhaustive lifecycle matrix, measured performance, independent reproducibility or full TalkBack acceptance is inferred. Store submission and cross-store migration remain separate work.

The pre-merge candidate handoff used the exact-source combined CI bundle: five applications and two technical files. This November 4 amendment itself granted no merge, tag, publication, credential or permission authority. The maintainer then approved reusing the preceding desktop screenshot without altering its pixels or claiming a new capture. That was the November 4 choice, now superseded by the new approved capture and copy in the November 6 amendment below. A tag-triggered release rebuild must still be verified against its own exact source and uploaded files.

## Unified-design screenshot and release-scope amendment — November 6, 2026

The maintainer explicitly chose to include the unified visual redesign across Home, About, gameplay, auxiliary screens and dialogs in **Sudokura v1.4.0**. General real-device Android and Linux visual/functional smoke acceptance was reported for the implemented UI; specialized compatibility and upgrade checks retain their documented status and limitations.

The November 4 decision to reuse the v1.3.9 desktop screenshot is **superseded**. The approved current desktop image `docs/images/sudokura-v1.4.0.png` is a genuine 1024 × 720 capture of the redesigned Linux app. Six approved, genuine 1080 × 1920 English Android emulator screenshots replace the earlier phone-image set at the canonical Fastlane paths; five use the dark theme and Saved Games uses the light theme. The images were reviewed with the updated README, gallery, changelog and release notes. Historical screenshots are not replaced.

This is a presentation and documentation amendment, not evidence of production release readiness. In particular, the current debug APK acceptance does not replace source-exact production signing, identity/update safety, required CI/package validation, or the separate merge/tag/publication gates. The November 4 scope of deferral for extended TalkBack, performance and 16 KiB emulator troubleshooting remains as documented; all unverified behavior must be disclosed rather than claimed as passed. F-Droid and Google Play remain separate future channels.
