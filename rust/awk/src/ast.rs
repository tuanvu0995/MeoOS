//! The parsed program.

use alloc::boxed::Box;
use alloc::rc::Rc;
use alloc::string::String;
use alloc::vec::Vec;
use posixre::Regex;

/// Where a variable lives.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Var {
    Global(usize),
    Local(usize),
}

/// The variables with a meaning of their own: the first globals, in the order of [`SPECIAL`].
pub const SPECIAL: &[&str] = &[
    "NR", "NF", "FNR", "FS", "RS", "OFS", "ORS", "SUBSEP", "FILENAME", "RSTART", "RLENGTH", "CONVFMT", "OFMT",
    "ARGC", "ARGV", "ENVIRON",
];
pub const NR: usize = 0;
pub const NF: usize = 1;
pub const FNR: usize = 2;
pub const FS: usize = 3;
pub const RS: usize = 4;
pub const OFS: usize = 5;
pub const ORS: usize = 6;
pub const SUBSEP: usize = 7;
pub const FILENAME: usize = 8;
pub const RSTART: usize = 9;
pub const RLENGTH: usize = 10;
pub const CONVFMT: usize = 11;
pub const OFMT: usize = 12;
pub const ARGC: usize = 13;
pub const ARGV: usize = 14;
pub const ENVIRON: usize = 15;

pub enum Expr {
    Num(f64),
    Str(Rc<[u8]>),
    /// A regular expression literal: an index into [`Program::regexes`]. Alone it means `$0 ~ /re/`.
    Regex(usize),
    Var(Var),
    Field(Box<Expr>),
    Element(Var, Vec<Expr>),
    /// The target is `Var`, `Field` or `Element`; the operator is that of `+=` and the like.
    Assign(Box<Expr>, Option<char>, Box<Expr>),
    /// `++` and `--`: target, step, whether the new value is the result.
    Step(Box<Expr>, f64, bool),
    Negate(Box<Expr>),
    Plus(Box<Expr>),
    Not(Box<Expr>),
    Arithmetic(char, Box<Expr>, Box<Expr>),
    Concat(Box<Expr>, Box<Expr>),
    And(Box<Expr>, Box<Expr>),
    Or(Box<Expr>, Box<Expr>),
    Compare(&'static str, Box<Expr>, Box<Expr>),
    /// `~`, or with `true` the negated `!~`.
    Match(Box<Expr>, Box<Expr>, bool),
    In(Vec<Expr>, Var),
    Condition(Box<Expr>, Box<Expr>, Box<Expr>),
    Call(usize, Vec<Expr>),
    Builtin(&'static str, Vec<Expr>),
    /// `getline [target] [< file]`
    Getline(Option<Box<Expr>>, Option<Box<Expr>>),
    /// `(a, b)`: only for `in` and the argument list of `print`.
    List(Vec<Expr>),
}

pub enum Stmt {
    Expr(Expr),
    /// `print` or (with `true`) `printf`, the arguments, and `>` or `>>` with the file.
    Print(bool, Vec<Expr>, Option<(bool, Expr)>),
    If(Expr, Box<Stmt>, Option<Box<Stmt>>),
    While(Expr, Box<Stmt>),
    DoWhile(Box<Stmt>, Expr),
    For(Option<Box<Stmt>>, Option<Expr>, Option<Box<Stmt>>, Box<Stmt>),
    ForIn(Var, Var, Box<Stmt>),
    Break,
    Continue,
    Next,
    NextFile,
    Exit(Option<Expr>),
    Return(Option<Expr>),
    /// One element, or with `None` all of them.
    Delete(Var, Option<Vec<Expr>>),
    Block(Vec<Stmt>),
}

pub enum Pattern {
    Always,
    Expr(Expr),
    Range(Expr, Expr),
}

pub struct Rule {
    pub pattern: Pattern,
    /// `None`: print the record.
    pub action: Option<Stmt>,
}

pub struct Function {
    pub name: String,
    pub params: usize,
    pub body: Stmt,
}

pub struct Program {
    pub begin: Vec<Stmt>,
    pub rules: Vec<Rule>,
    pub end: Vec<Stmt>,
    pub functions: Vec<Function>,
    /// The names of the global variables.
    pub globals: Vec<String>,
    pub regexes: Vec<Rc<Regex>>,
}
