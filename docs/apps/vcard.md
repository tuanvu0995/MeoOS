# The contacts folder and the `vcard` crate

The user's contacts are vCard files. The Contacts app ([contacts.md](contacts.md)) writes them; the crate
`rust/vcard` reads them, for Contacts and for any other program that may read the folder, so that all of them see
the same people, find them the same way and name an email address the same way.

The crate is `no_std` (with `alloc`), makes no system calls of its own and has no third-party dependencies. Its
one dependency is `rust/textfold` of this repository (text without case and accents).

## The folder

`~/.appdata/contacts/` (`vcard::FOLDER`, below the home folder).

* One contact is one file holding exactly one card. A file with no card, more than one, or a damaged one is not a
  contact; it is passed over and counted, and never changed by a reader.
* Every file whose name ends in `.vcf` is read. The name says nothing: Contacts gives new files 16 random
  hexadecimal digits, and readers must not depend on that.
* Links and folders are passed over. Other files (a `*.tmp` of a save in progress) are not read.
* A save writes a temporary file and renames it, so a reader sees the old or the new card, never half of one. There
  is no change notification: read the folder again to see changes.
* A folder that does not exist means no contacts.

## The card

Read: versions 3.0 and 4.0. Written: 4.0, lines folded at 75 bytes without splitting a character.

| Property | Field of `Card` | Use |
|---|---|---|
| `N`, `FN` | `first`, `last`, `middle`, `prefix`, `suffix`, `full` | names; middle name, prefix and suffix are kept though not shown; `FN` is kept until a name changes; without `N` the last word of `FN` is the last name |
| `ORG` | `company`, `units` | the first part is the company, further units are kept |
| `EMAIL`, `TEL` | `emails`, `phones` | `TYPE` work, home, cell give the label; other types and parameters are kept |
| `ADR` | `address` | shown as one line; its seven parts are kept until the line is changed, then the text is the street |
| `BDAY` | `birthday` | shown as a date when it is one, else as it stands |
| `NOTE` | `note` | the note |
| everything else | `extras` | written back line for line, in its group; also a second `N`, `ORG`, `ADR`, `BDAY` or `NOTE` |

`CHARSET` and `ENCODING` parameters of the properties above are dropped. Bytes that are not UTF-8 are replaced.
Version 2.1 is not read.

The name shown for a person is first and last name; without them `FN`, else the company, the first email address
or the first phone number. A card with none of these is refused.

## Limits

Everything read is untrusted: nothing panics, and what is over a limit is skipped. Values are plain text from
outside: a program that shows or sends them must not take them as markup or as header lines.

| Limit | Value |
|---|---|
| one card, and so one contact's file | 256 KB, 1000 lines |
| contacts of a folder | 20 000 |
| all files of a folder | 64 MB |
| directory entries `load` looks at | 100 000 |
| email addresses, phone numbers of a contact | 32 each; more are kept unshown |
| cards of one file, when a file is imported | 5000 |

Files are taken in the order of their names, so at a limit every reader keeps the same contacts.

## Using the crate

From another repository, a path dependency (the path is from that repository's `Cargo.toml` to this one):

```toml
vcard = { path = "../c3os/rust/vcard", features = ["std"] }
```

`textfold` comes with it. The feature `std` adds `AddressBook::load`; MeoOS apps (`no_std`) leave it out. Builds
for `aarch64-unknown-linux-musl` and `x86_64-unknown-linux-musl`, and for the bare-metal targets of the apps.

```rust
let home = std::env::var("HOME").unwrap_or_default();
let book = vcard::AddressBook::load(std::path::Path::new(&home).join(vcard::FOLDER))?;
for person in book.search("ada", 10) {
    println!("{} <{}>", person.name(), person.emails().next().unwrap_or(""));
}
let names = book.lookup(&["ada@example.org"]); // [Some("Ada Lovelace")] or [None]
```

| Item | What it does |
|---|---|
| `AddressBook::load(folder) -> io::Result<AddressBook>` | reads the folder (feature `std`) |
| `AddressBook::from_files(contents)` | the same from file contents, for a program with its own file calls |
| `people() -> &[Person]`, `skipped() -> usize` | everybody in the order of the Contacts list; files that are no contact |
| `search(text, limit) -> Vec<&Person>` | every word of `text` in the name or an email address, without regard to case and accents; nothing for an empty text; people without an address are found too |
| `lookup(addresses) -> Vec<Option<&str>>` | a name per address: the whole address, ASCII case aside; a shared address names the first in the list |
| `Person::name()`, `company()`, `emails()`, `card()` | what is known of a person |
| `parse(bytes) -> Parsed`, `write(&Card) -> String` | the format, for any vCard file |
| `FolderReader`, `is_contact_file` | the folder's rules, for a reader that keeps its own list (Contacts) |
| `Query`, `sort_key`, `order`, `letter`, `phone_key` | the matching and order of the Contacts list |

## Licence

The crate is under the GNU AGPL, version 3 or later, like the rest of the system ([licensing.md](../project/licensing.md)).
It is not part of the App SDK, so a program that links it is bound by the AGPL.

## Tests

```sh
cargo test --manifest-path rust/vcard/Cargo.toml
```
