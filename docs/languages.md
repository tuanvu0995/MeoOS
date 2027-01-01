# Languages of the Editor

Editor colors and indents source code by **language packages**. No language is built in: a package is data only,
installed at `/data/languages/lang-<name>/` with one file the Editor reads, `language.conf`. The packages of this
repository are in `languages/`; their `package.conf` is for the package system, which installs them.

Code: `sdk/rust/meokit/src/highlight.rs` and `highlight/` (the format, the coloring, the states of lines; no drawing,
host-tested by `tools/test_highlight.rs`), `rust/c3apps/src/languages.rs` (finding the installed ones).

## language.conf, format 1

UTF-8, at most 32 KB. One `key = value` per line; empty lines and lines that start with `;` are skipped (`#` is no
comment sign). Keys marked * may repeat. Lists are separated by spaces; in a word of a list `\s` is a space and
`\\` a backslash.

| Key | Value | Limit |
|---|---|---|
| `format` | `1`; must be the first line | |
| `name` | what the status bar says; required | 23 bytes |
| `extensions`* | endings of file names, without the dot | 16 |
| `files`* | whole file names (they count before endings) | 16 |
| `case` | `sensitive` (default) or `insensitive`, for the three word lists | |
| `line-comment`* | the sign that comments out the rest of a line; with `spaced` after it, only at the start of a line or after white space | 2 |
| `block-comment`* | `start end [nested]` | 2 |
| `string`* | `start end [escape=X] [multiline] [raw-hash] [char]` | 8 |
| `keyword`*, `type`*, `constant`* | words | 1,024 in all, 63 bytes each |
| `function-call` | `yes`: a word directly before `(` is a function | |
| `number` | `yes`: color numbers | |
| `line-start`* | a sign that colors its word at the start of a line, as `#` in C | 4 |
| `capital-types` | `yes`: a word that begins with a capital letter and has a small one has the type color | |
| `macro-call` | `yes`: a word directly before `!(`, `![` or `!{` has the function color, the `!` with it | |
| `line-key`* | a sign after which the first name (or dotted name) of a line, after white space or `- `, has the function color | 2 |
| `tag-names` | `yes`: the word right after `<` or `</` has the keyword color | |
| `word-chars` | further characters that belong to words | 8 |
| `brackets` | pairs such as `() [] {}` | 4 |
| `indent` | `spaces N` (1 to 8; default `spaces 4`) or `tab` | |
| `indent-after`* | line endings after which the next line is indented | 8 |

With `raw-hash` any number of `#` may stand before the last character of `start`, and the string ends at `end`
followed by as many (Rust: `r" "` covers `r"…"` and `r#"…"#`). When several starts match, the longest wins. Without
`multiline` a string ends with its line, unless the line ends in the escape. With `char` the sign opens only if it
closes again after one character or one escape (`\n`, `\x41`, `\u{1F600}`); otherwise it is plain text, so a Rust
lifetime stays plain and `'"'` opens no string. A delimiter is at most 63 bytes, like any word.

The file is not trusted. An unknown key is skipped. A limit passed, a wrong format line, a line without `=`, a file
that is too large or not UTF-8: the whole language is unavailable and its files open as plain text. No part of the
file is used as a pattern.

**What the format cannot say** (version 1), so these are colored wrongly or not at all: regular expression
literals (JavaScript): a quote in one miscolors at most its own line, but a backtick, whose strings span lines,
colors what follows until the next one; tags and attributes beyond the tag's name (HTML); keys of CSS
declarations (a `line-key` of `:` would color selectors such as `a:hover` too); quoted keys.

## In the Editor

The language is chosen by the file's name. The status bar shows it ("Plain text" otherwise); a click lists "Plain
text" and the installed ones (a check mark on the one in use), and the choice holds until another file is opened. The
folder is read again when the window gets the focus. "Get languages..." at the end of the list opens Software on its
Languages tab.

With a language the Editor shows line numbers, colors the text (View > Syntax colours turns that off), marks the
bracket that matches the one at the caret (not ones in strings or comments, at most 100,000 bytes away), indents
after the language's openings, takes one step back when a closing bracket is typed on a blank indented line, and
Ctrl+/ comments lines out and back. Colors: keyword pink, function blue, type teal, string green, number and
constant yellow, comment the dim text color.

**Large files.** A line's colors follow from the line and what the line before left open (a comment or string).
Those states are worked out up to the lines in view first and the rest in slices while the app is idle; after an
edit only until a line's state is what it was. Lines over 10,000 bytes are not colored.
