//! The unit tests of the parts that need no screen and no system, on the development computer. Not part of the
//! app; docs/apps/calculator.md, "Tests", has the commands.

extern crate alloc;

mod bill;
mod dec;
mod expr;

use bill::{Bill, Op};
use dec::{Dec, MathError};
use expr::{eval, Error};

fn d(s: &str) -> Dec {
    Dec::parse(s).unwrap().unwrap()
}

fn v(s: &str) -> String {
    eval(s).unwrap().money()
}

fn err(s: &str) -> String {
    eval(s).unwrap_err().message()
}

fn bill_of(lines: &[(char, &str)]) -> Bill {
    let mut b = Bill::new();
    for &(op, text) in lines {
        if op != '+' {
            assert!(b.type_char(op));
        }
        assert!(b.paste(text));
        assert!(b.commit());
        assert_eq!(b.error, None, "{}", text);
    }
    b
}

#[test]
fn numbers_parse_and_round() {
    assert_eq!(d("12").raw(), 12_000_000_000_000);
    assert_eq!(d(".5").raw(), 500_000_000_000);
    assert_eq!(d("3.").raw(), 3_000_000_000_000);
    assert_eq!(d("0.0000000000015").raw(), 2); // the 13th place rounds half up
    assert_eq!(d("0.0000000000014999").raw(), 1);
    assert!(Dec::parse(".").is_none());
    assert!(Dec::parse("1.2.3").is_none());
    assert_eq!(Dec::parse("1000000000000000000000000"), Some(Err(MathError::TooLarge)));
    assert!(Dec::parse("999999999999999999999999").unwrap().is_ok());
}

#[test]
fn money_format() {
    assert_eq!(d("0").money(), "0.00");
    assert_eq!(d("1250000").money(), "1,250,000.00");
    assert_eq!(d("999.995").money(), "1,000.00");
    assert_eq!(d("0.125").money(), "0.13");
    assert_eq!(d("0.124999").money(), "0.12");
    assert_eq!(d("0.004").neg().money(), "0.00");
    assert_eq!(d("2.345").neg().money(), "-2.35"); // half away from zero
    assert_eq!(d("123456.7").money(), "123,456.70");
    assert_eq!(d("1234567.891").plain(), "1234567.89");
}

#[test]
fn arithmetic() {
    assert_eq!(v("10/2+5"), "10.00");
    assert_eq!(v("49.99*3"), "149.97");
    assert_eq!(v("10.25*5"), "51.25");
    assert_eq!(v("(3+4)*2"), "14.00");
    assert_eq!(v("2+3*4"), "14.00");
    assert_eq!(v("2-3-4"), "-5.00");
    assert_eq!(v("8/4/2"), "1.00");
    assert_eq!(v("-3*-2"), "6.00");
    assert_eq!(v("-(2+3)"), "-5.00");
    assert_eq!(v(" 1 + 2 "), "3.00");
    // exact decimals: 0.1 + 0.2 is 0.3, no binary rounding
    assert_eq!(eval("0.1+0.2").unwrap(), d("0.3"));
    assert_eq!(eval("1/3").unwrap().raw(), 333_333_333_333);
    assert_eq!(eval("2/3").unwrap().raw(), 666_666_666_667);
    assert_eq!(eval("-2/3").unwrap().raw(), -666_666_666_667);
    assert_eq!(eval("1/3*3").unwrap().raw(), 999_999_999_999);
    assert_eq!(v("1/3*3"), "1.00");
}

#[test]
fn functions() {
    assert_eq!(v("abs(-4.5)"), "4.50");
    assert_eq!(v("ceil(4.01)"), "5.00");
    assert_eq!(v("ceil(-4.99)"), "-4.00");
    assert_eq!(v("ceil(7)"), "7.00");
    assert_eq!(v("max(1, 7, 3)"), "7.00");
    assert_eq!(v("min(4,-2)"), "-2.00");
    assert_eq!(v("MAX(2)"), "2.00");
    assert_eq!(v("pow(2,10)"), "1,024.00");
    assert_eq!(v("pow(1.1,2)"), "1.21");
    assert_eq!(v("pow(5,0)"), "1.00");
    assert_eq!(v("pow(0,0)"), "1.00");
    assert_eq!(eval("pow(2,-2)").unwrap(), d("0.25"));
    assert_eq!(eval("pow(1,100000000000)").unwrap(), Dec::ONE);
    assert_eq!(eval("pow(10,-30)").unwrap(), Dec::ZERO);
    assert_eq!(eval("sqrt(16)").unwrap(), d("4"));
    assert_eq!(eval("sqrt(2)").unwrap().raw(), 1_414_213_562_373);
    assert_eq!(eval("sqrt(0.25)").unwrap(), d("0.5"));
    assert_eq!(eval("sqrt(0)").unwrap(), Dec::ZERO);
    assert_eq!(eval("sqrt(3)").unwrap().raw(), 1_732_050_807_569); // 1.7320508075688772: rounded up
    assert_eq!(v("sqrt(pow(3,2)+pow(4,2))"), "5.00");
}

#[test]
fn math_errors() {
    assert_eq!(err("12/0"), "Cannot divide by zero.");
    assert_eq!(err("1/(2-2)"), "Cannot divide by zero.");
    assert_eq!(err("pow(0,-1)"), "Cannot divide by zero.");
    assert_eq!(err("sqrt(-1)"), "Cannot take the square root of a negative number.");
    assert_eq!(err("pow(2,0.5)"), "The power must be a whole number.");
    assert_eq!(err("pow(10,24)"), "The number is too large.");
    assert_eq!(err("pow(0.000001,-5)"), "The number is too large.");
    assert_eq!(err("999999999999999999999999+1"), "The number is too large.");
    assert_eq!(err("100000000000000*10000000000"), "The number is too large.");
    assert_eq!(err("1/0.0000000000001"), "Cannot divide by zero."); // rounds to 0 when read
    assert!(eval("999999999999999999999999*1").is_ok());
    assert!(eval("-999999999999999999999999").is_ok());
    assert_eq!(err("1000000000000/0.000000000001"), "The number is too large.");
    assert_eq!(eval("100000000000/0.000000000001").unwrap(), d("100000000000000000000000"));
}

#[test]
fn syntax_errors() {
    assert_eq!(err("3+"), "The line ends too early.");
    assert_eq!(err("(3+4"), "A closing bracket is missing.");
    assert_eq!(err("3+4)"), "A bracket closes that was not opened.");
    assert_eq!(err("2(3)"), "Unexpected \"(\".");
    assert_eq!(err("cos(1)"), "Unknown function: cos.");
    assert_eq!(err("pi*2"), "Unknown name: pi.");
    assert_eq!(err("sqrt 4"), "sqrt needs its numbers in brackets.");
    assert_eq!(err("sqrt(1,2)"), "sqrt takes 1 number.");
    assert_eq!(err("pow(1)"), "pow takes 2 numbers.");
    assert_eq!(err("max()"), "max takes at least 1 number.");
    assert_eq!(err("1..2"), "\"1..2\" is not a number.");
    assert_eq!(err("1,2"), "Unexpected \",\".");
    assert!(matches!(eval(&"(".repeat(40)), Err(Error::Syntax(_))));
    assert_eq!(err(&format!("{}1{}", "(".repeat(40), ")".repeat(40))), "Too many brackets inside each other.");
    assert_eq!(v(&format!("{}1{}", "(".repeat(30), ")".repeat(30))), "1.00");
    for s in [&"-".repeat(100) as &str, "1+", "/", ")", "max(", "abs(,)", "9*", "."] {
        assert!(eval(s).is_err(), "{}", s);
    }
}

#[test]
fn the_bill_of_the_drawings() {
    let b = bill_of(&[('+', "10/2+5"), ('+', "49.99*3"), ('+', "10.25*5")]);
    assert_eq!(b.total.money(), "211.22");
    assert_eq!(b.lines.len(), 3);
    let b2 = bill_of(&[('+', "10/2+5"), ('+', "49.99*3"), ('+', "10.25*5"), ('-', "20"), ('*', "1.1")]);
    assert_eq!(b2.total.money(), "210.34");
    assert_eq!(b2.lines[3].op, Op::Sub);
    assert_eq!(b2.lines[4].op, Op::Mul);
}

#[test]
fn typing_and_operators() {
    let mut b = Bill::new();
    assert!(b.type_char('*'));
    assert_eq!(b.op, Op::Mul);
    assert!(b.type_char('/'));
    assert_eq!(b.op, Op::Div);
    assert!(b.backspace()); // empty line: back to +
    assert_eq!(b.op, Op::Add);
    assert!(!b.backspace());
    for c in "(3+4)*2".chars() {
        assert!(b.type_char(c));
    }
    assert_eq!(b.typing, "(3+4)*2");
    assert_eq!(b.live().unwrap().money(), "14.00");
    assert!(!b.type_char('%'));
    assert!(!b.type_char('é'));
    b.move_caret(i32::MIN);
    assert!(b.type_char('-')); // not empty: a character, not the operator
    assert_eq!(b.typing, "-(3+4)*2");
    assert_eq!(b.op, Op::Add);
    b.move_caret(-1);
    assert!(b.delete());
    assert_eq!(b.typing, "(3+4)*2");
    assert!(b.move_caret(i32::MAX));
    assert!(b.backspace());
    assert_eq!(b.typing, "(3+4)*");
    assert_eq!(b.live(), None); // not readable: nothing shown
    assert!(b.commit());
    assert_eq!(b.error.as_deref(), Some("The line ends too early."));
    assert!(b.lines.is_empty());
    assert!(b.type_char('3'));
    assert_eq!(b.error, None);
    assert!(b.commit());
    assert_eq!(b.total.money(), "21.00"); // (3+4)*3
    assert!(b.typing.is_empty());
    assert_eq!(b.op, Op::Add);
    assert!(!b.commit()); // nothing typed
}

#[test]
fn bad_line_stays() {
    let mut b = bill_of(&[('+', "10")]);
    b.paste("12/0");
    assert!(b.commit());
    assert_eq!(b.error.as_deref(), Some("Cannot divide by zero."));
    assert_eq!(b.typing, "12/0");
    assert_eq!(b.lines.len(), 1);
    // dividing the total by a line worth zero
    b.clear_all();
    let mut b = bill_of(&[('+', "10")]);
    b.type_char('/');
    b.paste("0");
    b.commit();
    assert_eq!(b.error.as_deref(), Some("Cannot divide by zero."));
    assert_eq!(b.total.money(), "10.00");
}

#[test]
fn clear_undo_redo() {
    let mut b = bill_of(&[('+', "1"), ('+', "2")]);
    assert!(b.can_undo());
    b.type_char('5');
    assert!(b.clear_all());
    assert!(b.lines.is_empty() && b.typing.is_empty());
    assert_eq!(b.total, Dec::ZERO);
    assert!(!b.clear_all());
    assert!(b.undo());
    assert_eq!(b.lines.len(), 2);
    assert_eq!(b.typing, "5");
    assert_eq!(b.total.money(), "3.00");
    assert!(b.redo());
    assert!(b.lines.is_empty());
    assert!(b.undo());
    assert!(b.undo()); // the second Enter
    assert_eq!(b.lines.len(), 1);
    assert_eq!(b.typing, "2");
    assert_eq!(b.total.money(), "1.00");
    b.commit();
    assert!(!b.can_redo()); // a new change drops what could be redone
    assert_eq!(b.total.money(), "3.00");
}

#[test]
fn paste_one_line() {
    let mut b = Bill::new();
    assert!(b.paste("\n  -12.5*2 \nsecond line"));
    assert_eq!(b.op, Op::Sub);
    assert_eq!(b.typing, "12.5*2");
    b.move_caret(-2);
    assert!(b.paste("+1"));
    assert_eq!(b.typing, "12.5+1*2");
    assert!(!b.paste("€€"));
    assert!(b.undo());
    assert_eq!(b.typing, "12.5*2");
    let mut b = Bill::new();
    assert!(b.paste("1,250,000.50")); // what Copy total gives
    assert_eq!(b.typing, "1250000.50");
    let mut b = Bill::new();
    b.paste("-1,000");
    assert_eq!((b.op, b.typing.as_str()), (Op::Sub, "1000"));
    let mut b = Bill::new();
    b.paste("max(1,234)");
    assert_eq!(b.typing, "max(1,234)"); // not one number: kept
    let mut b = Bill::new();
    b.paste("12,34");
    assert_eq!(b.typing, "12,34");
    let mut b = Bill::new();
    b.paste(&"9".repeat(500));
    assert_eq!(b.typing.len(), bill::MAX_TYPING);
}

#[test]
fn copy_text() {
    let b = bill_of(&[('+', "10/2+5"), ('+', "49.99*3"), ('+', "10.25*5")]);
    // what calculator.py of the drawings, aligned(BILL), prints
    let want = "+ 10/2+5     10.00\n\
                + 49.99*3   149.97\n\
                + 10.25*5    51.25\n\
                ------------------\n\
                \x20 Total     211.22";
    assert_eq!(b.copy_text(), want);
    assert_eq!(b.total_text(), "211.22");
    let long = bill_of(&[('+', "1250000"), ('-', "max(1,2)+abs(-3)")]);
    let text = long.copy_text();
    let lines: Vec<&str> = text.lines().collect();
    assert_eq!(lines[0], "+ 1250000           1,250,000.00");
    assert_eq!(lines[1], "- max(1,2)+abs(-3)          5.00");
    assert_eq!(lines[2], "-".repeat(32));
    assert_eq!(lines[3], "  Total             1,249,995.00");
    assert_eq!(Bill::new().copy_text(), "----------------\n  Total     0.00");
}

#[test]
fn csv_file() {
    let b = bill_of(&[('+', "10/2+5"), ('*', "max(1, 2)")]);
    assert_eq!(b.csv(), "name,op,calc,value\n1,+,10/2+5,10.00\n2,*,\"max(1, 2)\",2.00\n,,Total = ,20.00\n");
    let big = bill_of(&[('+', "1250000")]);
    assert!(big.csv().ends_with(",,Total = ,1250000.00\n"));
}
