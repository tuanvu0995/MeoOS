# Calculator

The Calculator app (`calculator`) is a running bill, like the paper tape of an adding machine: each line has an
operator and an expression, Enter adds the line to the total, and the lines stay on the bill. It follows dcalc (a
calculator for the terminal, MIT licence) in what a line is and in its CSV file; no code is taken from it. It is a
system app in a folder of its own ([app-layout.md](../development/app-layout.md)) and has no dependencies outside the repository.

## Using it

The window shows the committed lines, the line being typed (on a light band, with the caret), a dashed rule and
the total. The footer counts the committed lines and has the Copy button.

* **A line** is an operator and an expression. The operator is `+` unless another is typed first: on an empty line
  `+`, `-`, `*` and `/` choose the operator instead of going into the line. Enter applies the line to the total:
  `total = total <op> value`, in the order of the lines. `-` is shown in red, `*` and `/` in pink, `+` dim.
* **While typing**, the line's value is shown at its right, dim, as soon as the line can be read; it is not in the
  total until Enter. An empty line or one that cannot be read shows nothing.
* **A line that cannot be added** stays where it is, with the reason under it in red, for example "Cannot divide
  by zero."; the next change to the line takes the message away.
* **Backspace** deletes the character before the caret; on an empty line it sets the operator back to `+`.
  Delete, Left, Right, Home and End work in the typed line. Committed lines are not edited.
* **Esc** (Edit, Clear all) clears the whole bill at once; Undo brings it back.
* A long bill scrolls; after every change the newest line and the total are in sight.

| Menu | Item | Keys | What it does |
|---|---|---|---|
| File | Export CSV... | Leader+E | saves the bill as a CSV file, through the system's save dialog |
| File | Close window, Quit | Leader+W, Leader+Q | the system's |
| Edit | Undo, Redo | Leader+Z, Leader+Shift+Z | an Enter, Clear all or Paste |
| Edit | Copy | Leader+C | the committed lines as aligned text, as the button does; it says "Copied" for 2 seconds |
| Edit | Copy total | Leader+Shift+C | the total as shown, `1,250,000.00` |
| Edit | Paste | Leader+V | the first line of the clipboard at the caret, without characters a line cannot hold; on an empty line a leading `+ - * /` chooses the operator; a number with thousands separators (`1,250,000.00`, as Copy total gives it) comes without them |
| Edit | Clear all | Esc | |
| Window, Help | | | the system's: Keyboard shortcuts, About Calculator |

### Expressions

Numbers (`12`, `0.5`, `.5`), `+ - * /` with the usual precedence, brackets, a minus (or plus) before a number,
bracket or function, and the functions `abs(x)`, `ceil(x)`, `sqrt(x)`, `pow(x, n)`, `max(a, b, ...)` and
`min(a, b, ...)`. Names are not case-sensitive. There are no constants, no trigonometry and no logarithms. Spaces
are allowed anywhere between the parts.

### Numbers

Calculation is exact in decimal, never in floating point: a value is a count of 10^-12 steps (`dec.rs`).

* Results keep **12 places**. What falls beyond them is rounded half away from zero: a typed number with more
  places, a product, a quotient (`1/3` is 0.333333333333, `2/3` is 0.666666666667).
* `sqrt` is rounded to the nearest 10^-12; the root of a negative number is an error.
* `pow` takes whole-number powers only, negative ones too (`pow(2, -2)` is 0.25); `pow(0, 0)` is 1, `pow(0, -1)` is
  a division by zero.
* A value must stay below 10^24 in size; beyond that the line fails with "The number is too large.".
* Division by zero, in a line or when `/` applies a line worth zero to the total, fails with "Cannot divide by
  zero.". A number so small that it rounds to 0 at 12 places is 0.
* **Shown** with two places, rounded half away from zero, with thousands separators: `1,250,000.00`, `-3.50`. A
  value that rounds to zero is `0.00`, never `-0.00`.

Messages for lines that cannot be read: "The line ends too early.", "A closing bracket is missing.", "A bracket
closes that was not opened.", `Unexpected "x".`, `"1..2" is not a number.`, "Unknown function: cos.", "Unknown
name: pi.", "sqrt needs its numbers in brackets.", "sqrt takes 1 number.", "pow takes 2 numbers.", "max takes at
least 1 number.", "Too many brackets inside each other." (more than 32).

### Copied text and CSV

Copy writes the committed lines in columns, then a rule and the total; `w` is the longest expression (at least 8)
and `n` the longest shown value or total:

```
+ 10/2+5     10.00
+ 49.99*3   149.97
+ 10.25*5    51.25
------------------
  Total     211.22
```

Export CSV writes what dcalc's exporter writes: the header `name,op,calc,value`, one row per committed line (the
name is the line number, calc the expression, value with two places and no separators) and a last row with the
total. Fields are quoted as Go's `encoding/csv` quotes them (a comma, a quote, a line break or a leading space).

```
name,op,calc,value
1,+,10/2+5,10.00
2,*,"max(1, 2)",2.00
,,Total = ,20.00
```

The bill is not kept when the app ends.

## For developers

### What is where

```
rust/c3apps/src/bin/calculator/
  main.rs       window: the bill, the typed line, the total, the footer; keys, menus, Export CSV
  bill.rs       lines, total, typed line and caret, undo, Copy text and CSV   (no screen, no system)
  expr.rs       the expression of a line: parser and evaluation               (no screen, no system)
  dec.rs        exact decimal numbers in an i128                              (no screen, no system)
  hosttest.rs   runs the unit tests of the last three on the development computer
  package.conf  icon.png  system
tests/cases/49_calculator.py   the window on QEMU
```

```mermaid
classDiagram
    class App {
        bill: Bill
        modal: Modal
        copied_at: Option~u32~
        follow: bool
        frame(ui)
        menus(ui) menu_choices(ui) keys(ui)
        roll(ui, rect) footer(ui, rect) dialogs(ui)
    }
    class Modal {
        <<enum>>
        None
        Saving(Chooser)
        Failed(String)
    }
    class Bill {
        lines: Vec~Line~
        total: Dec
        typing: String
        caret: usize
        op: Op
        error: Option~String~
        type_char(c) backspace() delete() move_caret(by)
        live() Option~Dec~
        commit() clear_all() paste(text)
        undo() redo()
        copy_text() total_text() csv()
    }
    class Snapshot {
        lines, total, typing, caret, op
    }
    class Line {
        op: Op
        expr: String
        value: Dec
    }
    class Op {
        <<enum>>
        Add Sub Mul Div
        apply(total, value) Result
    }
    class expr {
        <<module>>
        eval(s) Result~Dec, Error~
        allowed(c) bool
    }
    class Dec {
        i128 steps of 10^-12
        add sub mul div() Result
        neg abs ceil sqrt pow()
        parse(s) money() plain()
    }
    class MathError {
        <<enum>>
        DivideByZero TooLarge NegativeRoot FractionPower
    }
    App *-- Bill
    App *-- Modal
    Bill *-- "0..*" Line
    Bill *-- "0..64" Snapshot : undo, redo
    Line --> Op
    Bill ..> expr : eval
    expr ..> Dec
    Op ..> Dec
    Dec ..> MathError
```

`main.rs` holds no state of the bill: every key and menu item calls a method of `Bill`, which says whether
anything changed; a change scrolls the bill to its end in the next frame. Undo keeps whole snapshots (at most 64):
a bill is small, and a snapshot cannot go wrong the way an inverse operation can. Typing single characters is not
an undo step; Enter, Clear all and Paste are.

### Drawing

The window is 320 by 432 (at least 240 by 200) and drawn edge to edge with `Surface` calls inside one
`scroll_view` and a footer below it; the sizes are the constants at the top of `main.rs` and come from the design
(`calculator.py` of the design files):

* A line is 20 px high: 8 px padding, the operator (7 px, bold), 8 px gap, the expression, 8 px gap, the value at
  the right. The typed line is on `hover_bg`, its caret 1 by 14 px, 3 px from its top; when it is longer than its
  room it moves left so that the caret stays in sight. A committed expression that does not fit ends in "...".
* The message under a line is a 20 px row of its own; its text starts at 23 px, in `Font::Small` and `text_red`,
  in the middle of the row.
* 6 px below the lines a 1 px dashed rule (3 px dash, 2 px gap) in `line`, 8 px from both sides; 4 px under it a
  32 px line with the total in `Font::Large` at the right and a dim "=" 12 px left of it.
* 4 px above the first line and 6 px below the total. A bill taller than the window gets the 8 px scroll bar.
* The footer: a 1 px line, then 28 px of `bar_bg` with "N lines" (`Font::Small`, dim; committed lines only) and the
  64 px wide Copy button, both 8 px from the edges.

The icon is `icon.png` (docs/packages/packages.md "Icons"): plus, minus, times and equals in white on the red
tile. The top bar glyph is `plus`.

### Tests

The numbers, the expressions and the bill are tested on the development computer. From the root of the repository,
with `<out>` a folder outside it:

```sh
rustc --edition 2021 --test rust/c3apps/src/bin/calculator/hosttest.rs -o <out>/calculator-test
<out>/calculator-test
```

They cover reading and rounding numbers, the money format, exact arithmetic (`0.1+0.2` is 0.3), each function, the
limits (10^24, the 13th place, 32 brackets), every message, the bill of the design (211.22, then 210.34), typing
and operators, a line that stays, Clear all with Undo and Redo, Paste, the copied text (checked against the
design's `aligned()`) and the CSV file.

The window is tested on QEMU by `tests/cases/49_calculator.py` ([testing.md](../development/testing.md)): the empty bill, lines
and total, the typed line's value, a line that cannot be added, Clear all and Undo, Copy, Copy total and Paste,
Export CSV, a long bill that scrolls, and the menus.

```sh
ARCH=amd64 tests/run.sh 49_calculator
```

#### Pictures

With `C3_SHOTS=<folder>` the QEMU test saves every state as a picture in the dark and the light theme: `empty`,
`typing`, `error`, `copied`, `long` (the window) and `menu-file`, `menu-edit`, `menu-help` (the screen).

## Not done

* The bill is not saved; it is gone when the app ends.
* No memory keys, no percent, no history between bills.
