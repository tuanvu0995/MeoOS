# Contacts

The Contacts app (`contacts`) keeps the people the user knows: a list grouped by letter with search, a page for
each person with an edit form, and import and export of vCard files. It is a system app in a folder of its own
([app-layout.md](../development/app-layout.md)). It has no dependencies outside the repository. The files, their format and the
search are in the crate `rust/vcard`, which other programs use too ([vcard.md](vcard.md)).

## What is where

```
rust/c3apps/src/bin/contacts/
  main.rs       window, toolbar, keys, status bar, empty window, what an action does
  list.rs       the left column: letters and names, the held letter
  detail.rs     the page of one contact
  edit.rs       the edit form
  dialogs.rs    questions, file chooser, context menus, progress of an import
  menus.rs      the File and Edit menus
  store.rs      the files of the contacts
  book.rs       initials' tiles and duplicates                    (no screen, no system)
  form.rs       what the form holds and how it goes into a card   (no screen, no system)
  incoming.rs   what to do with a card another app handed over    (no screen, no system)
  outgoing.rs   what "Write email" hands to Mail                      (no screen, no system)
  hosttest.rs   runs the unit tests of the last four on the development computer
  package.conf  icon.png  system
rust/vcard/     vCard reading and writing, order, search, the folder's rules (vcard.md)
```

```mermaid
flowchart LR
    subgraph ui["window"]
        list["list.rs"] --> main["main.rs: App"]
        detail["detail.rs"] --> main
        edit["edit.rs: Editing"] --> main
        main --> dialogs["dialogs.rs: Modal"]
    end
    edit --> form["form.rs: Draft"]
    main --> store["store.rs: Store"]
    dialogs --> store
    store --> vcard["rust/vcard: parse, write, order"]
    main --> vcard
    main --> book["book.rs: tiles, duplicate"]
    other(["another app"]) -. handoff .-> dialogs
    dialogs --> incoming["incoming.rs: Incoming"]
    store --> files[("~/.appdata/contacts/*.vcf")]
```

## Using it

* The list is sorted by the name as shown (first name, then last name), without regard to case and accents, under
  the first letter of that name. Names that start with no letter stand under `#`, at the end. The letter of the
  top row stays at the top while the list scrolls.
* **Search** finds in names, company, email addresses and phone numbers. Every typed word has to be found in one of
  them, without regard to case and accents; in phone numbers spaces and punctuation are ignored. The matching
  parts are marked in the list and on the page, and the results stay grouped by letter.
  While something is typed, an X in the field clears it, as Esc does; when the selected contact is not among the
  results, the first result is selected.
* A contact has a first and a last name, a company, any number of email addresses and phone numbers labelled work,
  home, mobile or other, an address (one line), a birthday (shown and typed as `12 Apr 1991`, or `12 Apr`
  without the year; `1991-04-12` and `--04-12` can be typed too) and a
  note. It needs at least a name, a company, an email address or a phone number.
* Deleting asks first; Enter does not delete. There is no undo for a delete.
* While typed changes are not saved, choosing another contact, New or closing the window asks before they are
  dropped.

| Action | Keys |
|---|---|
| New contact | Leader+N |
| Import... | Leader+O |
| Edit contact | Leader+E, Enter or a double click |
| Find | Leader+F |
| Delete contact | Del |
| Previous, next | Up, Down |
| Leave the form, clear the search | Esc |

A right click on a name gives: Copy email, Edit, Export..., Delete.

## Files

One contact is one file, `~/.appdata/contacts/<16 hex digits>.vcf`, holding exactly one card. The name is random and
says nothing about the content. A save writes a temporary file beside it and renames it, and waits for the disk.
An import writes and renames the same way but does not wait, so a power cut in the seconds after an import can
lose some of the new contacts.

A file that cannot be read (damaged, over a limit, more than one card) is left untouched and counted in the
status bar. The folder, the properties that are read and written, and the limits are in [vcard.md](vcard.md).

### Import and export

**File > Import...**, opening a `.vcf` file in Files, dropping a `.vcf` file on the window, or starting `contacts <file.vcf>` reads the file and
asks before anything is added. A contact is skipped as already there when it has the same `UID` as one that is
here (or earlier in the file), or the same name and a shared email address or phone number; two contacts with the
same name and neither address nor number are the same when their company is. A skipped contact is not merged.

**Export contact...** and **Export all...** write one file; the file chooser suggests `contact.vcf` or
`contacts.vcf`.

A file from outside is untrusted: it is read only up to the limits, what cannot be read is counted and skipped, and
no file name comes from its content.

| Limit | Value |
|---|---|
| file of an import | 4 MB |

The limits of a card and of the folder are in [vcard.md](vcard.md#limits).

### From another app

**State:** works against the system's hand-off ([handoff.md](handoff.md)), tested on amd64 in QEMU with the test
app `sample` as the sender (`tests/cases/48_contacts_handoff.py`). Not built or run on ARM64. The real Mail app is not
tested: a stand-in with the id `meo-mail` takes the message.

`package.conf` declares `accepts = add text/vcard, open text/vcard`. Contacts asks for a waiting item when it
starts and on window event 24 (`Ui::handoff_requested`). An app that sends needs a real click within a second in its
focused window; the system shows its sheet when the sender is sandboxed or more than one app takes the type.

| Verb | What Contacts does |
|---|---|
| `add`, data with one card | opens the form of a new contact, filled from the card; nothing is saved before **Save** |
| `add`, more than one card | asks "Import N contacts?", as for a file |
| `open` | asks "Import N contacts?", as for a file |

When the system says that an item waits, Contacts takes items until there are none, and keeps them in order
(at most 8) until each has been shown; an item whose question was cut short (the window closed during
"Discard changes?") goes back to the front. When 8 wait, Contacts stops taking and fetches again as soon as one is
shown; the rest stays with the system, which drops an item it holds after 60 s, and the sender was told Ok when
it was queued, so a long pile of questions can lose the last items without the sender knowing. When the form holds unsaved changes,
"Discard changes?" is asked first; **Cancel** keeps the form and drops the item. A form filled from a card counts
as unsaved until it is saved. The data is untrusted: at most 1 MiB as bytes (the system's limit) or 4 MB as a
file, read within the limits of an import, and no file name comes from it. A card that is already there (the
same UID or email) is not looked for yet: saving the form makes a second contact. Closing the window while
"Discard changes?" is up for a received card keeps the card for the question about the close.

The files of the contacts belong to the signed-in user, so that user, and an app with the `contacts` permission
running for them, can read them.

## Tests

The format, the search and the folder's rules are tested with the crate ([vcard.md](vcard.md#tests)); the form
and the duplicates on the development computer too. From the root of the repository, with `<out>` a folder
outside it:

```sh
rustc --edition 2021 --crate-type rlib --crate-name textfold rust/textfold/src/lib.rs --out-dir <out>
rustc --edition 2021 --crate-type rlib --crate-name vcard rust/vcard/src/lib.rs --extern textfold=<out>/libtextfold.rlib --out-dir <out>
rustc --edition 2021 --test rust/c3apps/src/bin/contacts/hosttest.rs -L <out> --extern vcard=<out>/libvcard.rlib -o <out>/contacts-test
<out>/contacts-test
```

The window is tested on QEMU by `tests/cases/48_contacts.py` ([testing.md](../development/testing.md)): the empty window, a new
contact, import, search, the Edit menu by mouse, the questions before a change is lost or a contact deleted, the
row menu and export.

```sh
ARCH=amd64 tests/run.sh 48_contacts
```

`sample` is only in an image built with `TESTS=1` or `TEST_IMAGE=1`; the build of `tests/run.sh` has neither, so build
the image first (`make SOC=qemu-pc BUILD=build-test-amd64 TEST=1 TESTS=1 SANDBOX_DEMO=1`) and run with
`C3_SKIP_BUILD=1`. The case says so when `sample` is missing.

`tests/cases/48_contacts_handoff.py` builds a stand-in for Mail (a copy of the test package of
`rust/pkg-samples/handoff-pkg` under the id `meo-mail`) and tests, with `sample` as the sender, one card to add (the
form is filled and nothing is stored before Save), several cards and `open` (the import question), unsaved changes
("Discard changes?"), a second item while a question is open, Write email from the button and the menu (the data the
stand-in took), and the message without a mail app. `C3_SHOTS=<folder>` saves light and dark pictures.

### Write email

The envelope button after each email address in the detail pane, and **Write email** in the row menu (for the
contact's first plain address), hand `add` of type `message/rfc822` to the app `meo-mail`. The data is only headers and an
empty line, `To: Name <address>\r\n\r\n` (the name is quoted when it holds special characters; control
characters are dropped). Only one plain address is taken: exactly one `@` with text on both sides, and none of
`, ; < > " ( ) [ ] : \`, spaces or control characters. For any other value (a card can hold anything) there is no
envelope button, and **Write email** in the row menu is for the first address that is one (it is disabled when
there is none). A long address
is cut at its end so that the button stays in the pane. Contacts sends nothing itself: Mail opens a new message. When no app `meo-mail` is installed
(`Nothing`) Contacts says "There is no mail app to write with."; when it is busy with an earlier item it says so.
The mail app is the system's choice of the receivers of the type: Contacts names it as the target.

## Not done

* **Planned:** photos, groups, merging duplicates, birthdays in Calendar, CardDAV.
* The app icon has one accent colour, which is all the icon format of an app folder can hold.
