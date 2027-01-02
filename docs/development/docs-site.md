# The documentation site

The Markdown files of the repository, built into a static site with a menu, search that works offline,
Mermaid diagrams and an `llms.txt` for AI readers. The pages stay plain Markdown that reads well on GitHub:
there is no site-only syntax. Nothing built is committed, and the site is not published anywhere.

## Build it

Needs Python 3, `make` and Rust's `cargo`.

```sh
make docs-tools   # once: installs the pinned tools into ~/.cache/meoos-docs-tools
make docs         # build-docs/site/index.html
make docs-check   # both checks: the SDK reference is current and the site has no problem
make docs-api     # rewrites the generated tables of sdk-api.md
```

The tools are compiled from crates.io, so the first step needs the network and a few minutes.
`MEOOS_DOCS_TOOLS=<folder>` puts them somewhere else; `tools/docs.py build --out <folder>` changes where the
site goes. Open `index.html` directly or serve the folder with any static web server.

`make docs-check` fails on:

- a generated table of [sdk-api.md](../sdk/sdk-api.md) that differs from the doc comments;
- a relative link or `#heading` anchor that does not work in the repository, or not on the site;
- a page under `docs/` or `senfs/docs/` that is not in [README.md](../README.md) and that no page links to;
- a warning of mdBook, most often a `<word>` outside backticks, which both GitHub and the site swallow.

## How it is put together

```mermaid
flowchart LR
    index["docs/README.md<br/>the one index"] --> script["tools/docs.py"]
    pages["Markdown pages and<br/>the files they link to"] --> script
    script --> staged["build-docs/src<br/>same folder layout"]
    script --> llms["build-docs/site/llms.txt"]
    staged --> mdbook["mdBook and<br/>mdbook-mermaid"]
    mdbook --> site["build-docs/site"]
```

- **Menu and `llms.txt`** come from the tables of [README.md](../README.md): a section is a part of the menu, the
  link in the first cell is the page, the second cell is its description. There is no second list to keep. The
  title in the menu is the page's first `#` heading.
- **Pages that only another page links to** (for example `docs/<topic>/<page>.md`) are shown under that page.
- **Linked files** that are not pages (pictures, sources) are copied, so the link works on the site. A link to a
  folder shows a list of its files when the site is served by a web server.
- **A new documentation folder** needs a line in the index for each page; add the folder to `PAGE_DIRS` in
  `tools/docs.py` so that the check also finds pages that nobody listed.
- **Diagrams** are Mermaid code blocks, which GitHub draws too.
- **`llms.txt`** lists every indexed page with its description and links to the Markdown source, which is
  copied beside the HTML.

## The SDK reference

The tables of [sdk-api.md](../sdk/sdk-api.md) between `<!-- api: NAME -->` and `<!-- /api -->` come from the `///`
comments of `sdk/meosdk` and of the `sdk/rust/meokit` items it re-exports; `tools/apidoc.py` writes them from
rustdoc's JSON output. The text around them is written by hand. After changing a comment or an interface, run
`make docs-api` and commit the page with the code.

What appears:

- everything public in `meosdk` itself and everything it re-exports by name;
- of the modules re-exported whole (`ui`, `gfx`, `editor`, `fs`), only the items whose comment has the line
  `SDK: stable`, or `SDK: stable (group)` for the block `module:group`. Adding that line is what makes an item
  part of the SDK's promise;
- never an item or field marked `SDK: hidden`.

The script stops when an item has no block on the page, or a block has no items.

rustdoc writes JSON only on a nightly toolchain, so one dated nightly is pinned in `tools/apidoc.py`
(`NIGHTLY`, with the JSON format number `FORMAT`). Nothing else is built with it.

## Versions

The versions of the site's tools are pinned in `tools/docs.py` (`TOOLS`); [third-party-notes.md](../project/third-party-notes.md) says why
each tool is there.
