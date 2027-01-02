# Public release checklist

What must be settled before the project is made public or a release is published. This is an engineering list,
**not legal advice**; a lawyer should confirm whatever is decided. Where a line states a fact about a patent,
a lawsuit or another company's terms, check that it is still true before relying on it.

**Direction:** the project is open source. For each item, first look for a way to avoid the rights problem
altogether (draw our own, rename, leave the feature out, use a format with no known claim). Keep something that
carries a risk only as a written decision. The first publication is **source code only**: no system images.

Tick an item only when it is done. The decisions are listed in [licensing.md](licensing.md#decisions). The facts
about art and third-party code are in [third-party-notes.md](third-party-notes.md); which licence covers which
file is in [licensing.md](licensing.md).

## Before the source is published


- [x] **Publishing history.** The development history holds an earlier port with binary libraries, earlier art
      of unknown or unsuitable origin and personal e-mail addresses. Publish a new history that starts from the
      reviewed tree, with no old commits, branches or tags.
- [x] A clean clone with the submodule builds and boots by the commands in the [README](../../README.md) (macOS,
      ARM64, 4 cores).
- [ ] **Linux build instructions.** Untested; the README says so.
- [ ] **The names MeoOS and Lara** have not been checked in any trademark register. Get a legal review, and
      choose others if they do not pass.
- [ ] **The logo term.** The logo is kept out of the licences, with an additional permission under AGPL section 7
      ([NOTICE.md](../../NOTICE.md#the-meoos-name-and-logo)). A lawyer should check the wording.
- [ ] **Art sources.** They have not all been compared with the committed files. Compare them, and redraw
      anything whose origin cannot be shown.

## Before a system image or other binary is released

- [ ] **The release build is checked.** For every release: `tools/release-check.py <build dir>` passes (no test
      hooks, no TEST keys, no AAC, it boots; [testing.md](../development/testing.md#before-a-release)).

- [ ] **Licence texts in the image.** Generate them at build time, ship them compressed inside the system image
      and open them from Settings > About. **Planned:** no code yet. No image is released before this works.
- [ ] **AV1 and VP9 patent risk.** A lawsuit over AV1 was filed in 2026, and a patent pool exists for VP9. Get a
      legal review of AV1 before release; the VP9 risk is still open.
- [ ] **Missing inventory.** The crate list for x86_64 and the licences of the Rust standard libraries have not
      been collected.

### What each released image needs

No images are released now. Before the first one, each image needs all of the following. None of it is automated
yet. The section numbers are those of the AGPL text in [LICENSE](../../LICENSE).

- [ ] **A manifest for that image:** every package in it with its version and licence, and the build flags that
      decide which media decoders are in it. Project rule; it is also how the licence texts above are checked.
- [ ] **The exact source commit**, with the build scripts and the `senfs` commit it pins. The Corresponding Source
      includes "scripts to control those activities" (section 1). An image offered for download needs "equivalent
      access" to that source "in the same way through the same place" (section 6d; the source may be on another
      server if clear directions stand next to the image).
- [ ] **`LICENSE` and `NOTICE.md` inside the image**, not only beside it. Recipients must get a copy of the licence
      and the notices stay intact (sections 4 and 6). The third-party texts are the separate item above.
- [ ] **`SHA256SUMS` and a signature** of it next to the download. Project rule, not a licence condition.
- [ ] **A clean test without H.264 and H.265:** a build from a fresh clone passes `tools/release-check.py`, and it
      is confirmed that no H.264 or H.265 decoder is in the image. Project decision
      ([licensing.md](licensing.md#decisions)).
- [ ] **AGPL section 13 for the network services** (the SSH server and `httpd`, and any added later). The duty falls
      on whoever modifies the system: a modified version that users reach over a network must "prominently offer"
      them its Corresponding Source. Decide where a modified MeoOS makes that offer; there is no such place in the
      services today.

## Before new features in these areas

- [ ] **Optional codec download (H.264, H.265, AAC).** Get a legal review before the offer is made. It is offered
      ([codecs.md](../packages/codecs.md)) without that review: the project owner accepted the patent risk on 2026-12-27.
      Users choose to download FFmpeg from its publisher. MeoOS never ships or hosts it.
- [ ] **SMB.** Microsoft says that implementing it needs a licence. Look for another LAN file sharing protocol
      before writing any code.
- [ ] **exFAT.** A Microsoft patent is shown as active until about March 2027. FAT32 first; exFAT only after the
      patent has expired (check the date again then).

## Done

- [x] The system's licence is AGPL version 3 or later.
- [x] No AAC decoder, neither built nor as source; no H.264 decoder.
- [x] The app name TextEdit, also the name of another vendor's editor, is now Editor.
- [x] The logo, the arrow pointer and the window button colours in the sources are MeoOS's own drawings.
