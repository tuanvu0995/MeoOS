//! From words to the program, by recursive descent. Operator precedence is that of POSIX awk.

use crate::ast::*;
use crate::lex::{lex, Tok};
use alloc::boxed::Box;
use alloc::format;
use alloc::rc::Rc;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;
use posixre::{Regex, Syntax};

/// How deeply statements and expressions may nest: the parser and the interpreter use the stack for it.
const MAX_DEPTH: usize = 100;

pub const EXTENDED: Syntax = Syntax { extended: true, ignore_case: false };

type Parsed<T> = Result<T, String>;

struct Parser {
    toks: Vec<(Tok, u32)>,
    at: usize,
    depth: usize,
    globals: Vec<String>,
    /// The parameters of the function being parsed.
    locals: Vec<String>,
    functions: Vec<String>,
    regexes: Vec<Rc<Regex>>,
    /// Inside the arguments of `print`, where `>` redirects.
    in_print: bool,
}

pub fn parse(text: &[u8]) -> Parsed<Program> {
    let toks = lex(text)?;
    // functions may be called before they are defined
    let functions = toks
        .windows(2)
        .filter(|w| matches!(w[0].0, Tok::Word("function" | "func")))
        .filter_map(|w| match &w[1].0 {
            Tok::Name(n) | Tok::Call(n) => Some(n.clone()),
            _ => None,
        })
        .collect();
    let mut p = Parser {
        toks,
        at: 0,
        depth: 0,
        globals: SPECIAL.iter().map(|s| s.to_string()).collect(),
        locals: Vec::new(),
        functions,
        regexes: Vec::new(),
        in_print: false,
    };
    p.program()
}

fn is_lvalue(e: &Expr) -> bool {
    matches!(e, Expr::Var(_) | Expr::Field(_) | Expr::Element(..))
}

impl Parser {
    fn peek(&self) -> &Tok {
        &self.toks[self.at].0
    }

    fn peek_at(&self, n: usize) -> &Tok {
        &self.toks[(self.at + n).min(self.toks.len() - 1)].0
    }

    fn take(&mut self) -> Tok {
        let t = self.toks[self.at].0.clone();
        if self.at + 1 < self.toks.len() {
            self.at += 1;
        }
        t
    }

    fn fail<T>(&self, what: &str) -> Parsed<T> {
        Err(format!("line {}: {what}", self.toks[self.at].1))
    }

    fn is_op(&self, op: &str) -> bool {
        matches!(self.peek(), Tok::Op(o) if *o == op)
    }

    fn eat(&mut self, op: &str) -> bool {
        let found = self.is_op(op);
        if found {
            self.take();
        }
        found
    }

    fn eat_word(&mut self, word: &str) -> bool {
        let found = matches!(self.peek(), Tok::Word(w) if *w == word);
        if found {
            self.take();
        }
        found
    }

    fn expect(&mut self, op: &str) -> Parsed<()> {
        if self.eat(op) {
            Ok(())
        } else {
            self.fail(&format!("expected '{op}'"))
        }
    }

    fn newlines(&mut self) {
        while *self.peek() == Tok::Newline {
            self.take();
        }
    }

    fn terminators(&mut self) {
        while *self.peek() == Tok::Newline || self.is_op(";") {
            self.take();
        }
    }

    fn variable(&mut self, name: &str) -> Parsed<Var> {
        if let Some(i) = self.locals.iter().position(|l| l == name) {
            return Ok(Var::Local(i));
        }
        if self.functions.iter().any(|f| f == name) {
            return self.fail(&format!("{name} is a function"));
        }
        let index = self.globals.iter().position(|g| g == name).unwrap_or_else(|| {
            self.globals.push(name.to_string());
            self.globals.len() - 1
        });
        Ok(Var::Global(index))
    }

    fn name(&mut self) -> Parsed<Var> {
        match self.take() {
            Tok::Name(n) | Tok::Call(n) => self.variable(&n),
            _ => self.fail("expected a name"),
        }
    }

    fn program(&mut self) -> Parsed<Program> {
        let (mut begin, mut rules, mut end) = (Vec::new(), Vec::new(), Vec::new());
        let mut functions = Vec::new();
        self.terminators();
        while *self.peek() != Tok::End {
            if self.eat_word("function") || self.eat_word("func") {
                functions.push(self.function()?);
            } else if self.eat_word("BEGIN") {
                self.newlines();
                begin.push(self.block()?);
            } else if self.eat_word("END") {
                self.newlines();
                end.push(self.block()?);
            } else if self.is_op("{") {
                rules.push(Rule { pattern: Pattern::Always, action: Some(self.block()?) });
            } else {
                let first = self.expression()?;
                let pattern = if self.eat(",") {
                    self.newlines();
                    Pattern::Range(first, self.expression()?)
                } else {
                    Pattern::Expr(first)
                };
                let action = if self.is_op("{") { Some(self.block()?) } else { None };
                if action.is_none() && !matches!(self.peek(), Tok::Newline | Tok::End) && !self.is_op(";") {
                    return self.fail("syntax error");
                }
                rules.push(Rule { pattern, action });
            }
            self.terminators();
        }
        Ok(Program {
            begin,
            rules,
            end,
            functions,
            globals: core::mem::take(&mut self.globals),
            regexes: core::mem::take(&mut self.regexes),
        })
    }

    fn function(&mut self) -> Parsed<Function> {
        let name = match self.take() {
            Tok::Name(n) | Tok::Call(n) => n,
            _ => return self.fail("expected the name of the function"),
        };
        self.expect("(")?;
        while !self.eat(")") {
            match self.take() {
                Tok::Name(n) | Tok::Call(n) => self.locals.push(n),
                _ => return self.fail("expected a parameter"),
            }
            self.eat(",");
            self.newlines();
        }
        self.newlines();
        let body = self.block()?;
        let params = self.locals.len();
        self.locals.clear();
        Ok(Function { name, params, body })
    }

    fn block(&mut self) -> Parsed<Stmt> {
        self.expect("{")?;
        let mut list = Vec::new();
        self.terminators();
        while !self.eat("}") {
            if *self.peek() == Tok::End {
                return self.fail("missing '}'");
            }
            list.push(self.statement()?);
            self.terminators();
        }
        Ok(Stmt::Block(list))
    }

    fn statement(&mut self) -> Parsed<Stmt> {
        self.depth += 1;
        if self.depth > MAX_DEPTH {
            return self.fail("nested too deeply");
        }
        let s = self.statement_inner();
        self.depth -= 1;
        s
    }

    /// The statement that a loop or `if` governs; a lone `;` is empty.
    fn body(&mut self) -> Parsed<Stmt> {
        self.newlines();
        if self.eat(";") {
            return Ok(Stmt::Block(Vec::new()));
        }
        self.statement()
    }

    fn statement_inner(&mut self) -> Parsed<Stmt> {
        if self.is_op("{") {
            return self.block();
        }
        let word = match self.peek() {
            Tok::Word(w) => *w,
            _ => "",
        };
        match word {
            "if" => {
                self.take();
                let condition = self.parenthesized()?;
                let then = self.body()?;
                // `else` may follow on a later line or after a `;`
                let back = self.at;
                self.terminators();
                let other = if self.eat_word("else") {
                    Some(Box::new(self.body()?))
                } else {
                    self.at = back;
                    None
                };
                Ok(Stmt::If(condition, Box::new(then), other))
            }
            "while" => {
                self.take();
                let condition = self.parenthesized()?;
                Ok(Stmt::While(condition, Box::new(self.body()?)))
            }
            "do" => {
                self.take();
                let body = self.body()?;
                self.terminators();
                if !self.eat_word("while") {
                    return self.fail("expected 'while'");
                }
                Ok(Stmt::DoWhile(Box::new(body), self.parenthesized()?))
            }
            "for" => {
                self.take();
                self.for_loop()
            }
            _ => self.simple(),
        }
    }

    fn parenthesized(&mut self) -> Parsed<Expr> {
        self.expect("(")?;
        self.newlines();
        let e = self.expression()?;
        self.newlines();
        self.expect(")")?;
        Ok(e)
    }

    fn for_loop(&mut self) -> Parsed<Stmt> {
        self.expect("(")?;
        if matches!(self.peek(), Tok::Name(_)) && *self.peek_at(1) == Tok::Word("in") && *self.peek_at(3) == Tok::Op(")")
        {
            let key = self.name()?;
            self.take();
            let array = self.name()?;
            self.take();
            return Ok(Stmt::ForIn(key, array, Box::new(self.body()?)));
        }
        let init = if self.is_op(";") { None } else { Some(Box::new(self.simple()?)) };
        self.expect(";")?;
        self.newlines();
        let condition = if self.is_op(";") { None } else { Some(self.expression()?) };
        self.expect(";")?;
        self.newlines();
        let step = if self.is_op(")") { None } else { Some(Box::new(self.simple()?)) };
        self.expect(")")?;
        Ok(Stmt::For(init, condition, step, Box::new(self.body()?)))
    }

    fn at_end_of_statement(&self) -> bool {
        matches!(self.peek(), Tok::Newline | Tok::End) || self.is_op(";") || self.is_op("}")
    }

    /// A statement without a statement inside.
    fn simple(&mut self) -> Parsed<Stmt> {
        let word = match self.peek() {
            Tok::Word(w) => *w,
            _ => "",
        };
        match word {
            "print" | "printf" => {
                self.take();
                self.print(word == "printf")
            }
            "break" => {
                self.take();
                Ok(Stmt::Break)
            }
            "continue" => {
                self.take();
                Ok(Stmt::Continue)
            }
            "next" => {
                self.take();
                Ok(Stmt::Next)
            }
            "nextfile" => {
                self.take();
                Ok(Stmt::NextFile)
            }
            "exit" | "return" => {
                self.take();
                let value = if self.at_end_of_statement() { None } else { Some(self.expression()?) };
                Ok(if word == "exit" { Stmt::Exit(value) } else { Stmt::Return(value) })
            }
            "delete" => {
                self.take();
                let parens = self.eat("(");
                let array = self.name()?;
                let index = if self.eat("[") { Some(self.list("]")?) } else { None };
                if parens {
                    self.expect(")")?;
                }
                Ok(Stmt::Delete(array, index))
            }
            _ => Ok(Stmt::Expr(self.expression()?)),
        }
    }

    fn print(&mut self, formatted: bool) -> Parsed<Stmt> {
        let mut args = Vec::new();
        self.in_print = true;
        if !self.at_end_of_statement() && !self.is_op(">") && !self.is_op(">>") && !self.is_op("|") {
            args.push(self.expression()?);
            while self.eat(",") {
                self.newlines();
                args.push(self.expression()?);
            }
        }
        self.in_print = false;
        // `print (a, b)`
        if args.len() == 1 && matches!(args[0], Expr::List(_)) {
            if let Some(Expr::List(list)) = args.pop() {
                args = list;
            }
        }
        if self.is_op("|") {
            return self.fail("pipes are not supported");
        }
        let append = self.is_op(">>");
        let redirect = if self.eat(">") || self.eat(">>") { Some((append, self.expression()?)) } else { None };
        if formatted && args.is_empty() {
            return self.fail("printf needs a format");
        }
        Ok(Stmt::Print(formatted, args, redirect))
    }

    /// Expressions separated by commas up to `close`.
    fn list(&mut self, close: &str) -> Parsed<Vec<Expr>> {
        let saved = core::mem::replace(&mut self.in_print, false);
        let mut list = Vec::new();
        self.newlines();
        while !self.eat(close) {
            list.push(self.expression()?);
            self.newlines();
            if !self.eat(",") {
                self.expect(close)?;
                break;
            }
            self.newlines();
        }
        self.in_print = saved;
        Ok(list)
    }

    pub fn expression(&mut self) -> Parsed<Expr> {
        self.depth += 1;
        if self.depth > MAX_DEPTH {
            return self.fail("nested too deeply");
        }
        let e = self.assignment();
        self.depth -= 1;
        e
    }

    fn assignment(&mut self) -> Parsed<Expr> {
        let left = self.conditional()?;
        let op = match self.peek() {
            Tok::Op("=") => None,
            Tok::Op(o @ ("+=" | "-=" | "*=" | "/=" | "%=" | "^=")) => o.chars().next(),
            _ => return Ok(left),
        };
        if !is_lvalue(&left) {
            return self.fail("this cannot be assigned to");
        }
        self.take();
        self.newlines();
        Ok(Expr::Assign(Box::new(left), op, Box::new(self.expression()?)))
    }

    fn conditional(&mut self) -> Parsed<Expr> {
        let condition = self.or()?;
        if !self.eat("?") {
            return Ok(condition);
        }
        self.newlines();
        let yes = self.expression()?;
        self.newlines();
        self.expect(":")?;
        self.newlines();
        let no = self.expression()?;
        Ok(Expr::Condition(Box::new(condition), Box::new(yes), Box::new(no)))
    }

    fn or(&mut self) -> Parsed<Expr> {
        let mut left = self.and()?;
        while self.eat("||") {
            self.newlines();
            left = Expr::Or(Box::new(left), Box::new(self.and()?));
        }
        Ok(left)
    }

    fn and(&mut self) -> Parsed<Expr> {
        let mut left = self.membership()?;
        while self.eat("&&") {
            self.newlines();
            left = Expr::And(Box::new(left), Box::new(self.membership()?));
        }
        Ok(left)
    }

    fn membership(&mut self) -> Parsed<Expr> {
        let mut left = self.matching()?;
        while self.eat_word("in") {
            let array = self.name()?;
            let keys = match left {
                Expr::List(list) => list,
                one => vec![one],
            };
            left = Expr::In(keys, array);
        }
        Ok(left)
    }

    fn matching(&mut self) -> Parsed<Expr> {
        let mut left = self.comparison()?;
        while self.is_op("~") || self.is_op("!~") {
            let negated = self.take() == Tok::Op("!~");
            left = Expr::Match(Box::new(left), Box::new(self.comparison()?), negated);
        }
        Ok(left)
    }

    fn comparison(&mut self) -> Parsed<Expr> {
        let left = self.concatenation()?;
        let op = match self.peek() {
            Tok::Op(o @ ("<" | "<=" | "==" | "!=" | ">=")) => *o,
            Tok::Op(">") if !self.in_print => ">",
            _ => return Ok(left),
        };
        self.take();
        Ok(Expr::Compare(op, Box::new(left), Box::new(self.concatenation()?)))
    }

    /// Two values side by side are joined.
    fn concatenation(&mut self) -> Parsed<Expr> {
        let mut left = self.additive()?;
        loop {
            let starts_value = match self.peek() {
                Tok::Num(_) | Tok::Str(_) | Tok::Name(_) | Tok::Call(_) | Tok::Ere(_) => true,
                Tok::Op(o) => matches!(*o, "(" | "$" | "!" | "++" | "--"),
                Tok::Word(w) => *w == "getline" || crate::lex::BUILTINS.contains(w),
                _ => false,
            };
            if !starts_value {
                return Ok(left);
            }
            left = Expr::Concat(Box::new(left), Box::new(self.additive()?));
        }
    }

    fn additive(&mut self) -> Parsed<Expr> {
        let mut left = self.term()?;
        while self.is_op("+") || self.is_op("-") {
            let op = if self.take() == Tok::Op("+") { '+' } else { '-' };
            left = Expr::Arithmetic(op, Box::new(left), Box::new(self.term()?));
        }
        Ok(left)
    }

    fn term(&mut self) -> Parsed<Expr> {
        let mut left = self.unary()?;
        loop {
            let op = match self.peek() {
                Tok::Op("*") => '*',
                Tok::Op("/") => '/',
                Tok::Op("%") => '%',
                _ => return Ok(left),
            };
            self.take();
            left = Expr::Arithmetic(op, Box::new(left), Box::new(self.unary()?));
        }
    }

    fn unary(&mut self) -> Parsed<Expr> {
        self.depth += 1;
        if self.depth > MAX_DEPTH {
            return self.fail("nested too deeply");
        }
        let e = if self.eat("!") {
            self.unary().map(|e| Expr::Not(Box::new(e)))
        } else if self.eat("-") {
            self.unary().map(|e| Expr::Negate(Box::new(e)))
        } else if self.eat("+") {
            self.unary().map(|e| Expr::Plus(Box::new(e)))
        } else {
            self.power()
        };
        self.depth -= 1;
        e
    }

    fn power(&mut self) -> Parsed<Expr> {
        let base = self.postfix()?;
        if !self.eat("^") {
            return Ok(base);
        }
        // to the right, and `2^-1` is allowed
        Ok(Expr::Arithmetic('^', Box::new(base), Box::new(self.unary()?)))
    }

    fn postfix(&mut self) -> Parsed<Expr> {
        if self.is_op("++") || self.is_op("--") {
            let step = if self.take() == Tok::Op("++") { 1.0 } else { -1.0 };
            let target = self.primary()?;
            if !is_lvalue(&target) {
                return self.fail("++ and -- need a variable or a field");
            }
            return Ok(Expr::Step(Box::new(target), step, true));
        }
        let e = self.primary()?;
        if is_lvalue(&e) && (self.is_op("++") || self.is_op("--")) {
            let step = if self.take() == Tok::Op("++") { 1.0 } else { -1.0 };
            return Ok(Expr::Step(Box::new(e), step, false));
        }
        Ok(e)
    }

    fn regex(&mut self, pattern: &str) -> Parsed<Expr> {
        match Regex::new(pattern, EXTENDED) {
            Ok(r) => {
                self.regexes.push(Rc::new(r));
                Ok(Expr::Regex(self.regexes.len() - 1))
            }
            Err(e) => self.fail(&format!("/{pattern}/: {}", e.message())),
        }
    }

    fn primary(&mut self) -> Parsed<Expr> {
        match self.peek().clone() {
            Tok::Num(n) => {
                self.take();
                Ok(Expr::Num(n))
            }
            Tok::Str(s) => {
                self.take();
                Ok(Expr::Str(s.into()))
            }
            Tok::Ere(pattern) => {
                self.take();
                self.regex(&pattern)
            }
            Tok::Name(name) => {
                self.take();
                let var = self.variable(&name)?;
                if self.eat("[") {
                    let index = self.list("]")?;
                    if index.is_empty() {
                        return self.fail("an index is missing");
                    }
                    return Ok(Expr::Element(var, index));
                }
                Ok(Expr::Var(var))
            }
            Tok::Call(name) => {
                self.take();
                let Some(function) = self.functions.iter().position(|f| *f == name) else {
                    return self.fail(&format!("unknown function {name}"));
                };
                self.expect("(")?;
                Ok(Expr::Call(function, self.list(")")?))
            }
            Tok::Op("$") => {
                self.take();
                self.depth += 1;
                if self.depth > MAX_DEPTH {
                    return self.fail("nested too deeply");
                }
                // `$i++` is `($i)++`, `$++i` the field of the new i
                let of = if self.is_op("++") || self.is_op("--") { self.postfix()? } else { self.primary()? };
                self.depth -= 1;
                Ok(Expr::Field(Box::new(of)))
            }
            Tok::Op("(") => {
                self.take();
                let mut list = self.list(")")?;
                match list.len() {
                    0 => self.fail("empty parentheses"),
                    1 => Ok(list.remove(0)),
                    _ => Ok(Expr::List(list)),
                }
            }
            Tok::Word("getline") => {
                self.take();
                self.getline()
            }
            Tok::Word(w) if crate::lex::BUILTINS.contains(&w) => {
                self.take();
                let args = if self.eat("(") {
                    self.list(")")?
                } else if w == "length" {
                    Vec::new()
                } else {
                    return self.fail(&format!("{w} needs parentheses"));
                };
                self.builtin(w, args)
            }
            _ => self.fail("syntax error"),
        }
    }

    fn getline(&mut self) -> Parsed<Expr> {
        let target = match self.peek() {
            Tok::Name(_) | Tok::Op("$") => Some(Box::new(self.primary()?)),
            _ => None,
        };
        let file = if self.eat("<") { Some(Box::new(self.additive()?)) } else { None };
        Ok(Expr::Getline(target, file))
    }

    fn builtin(&mut self, name: &'static str, args: Vec<Expr>) -> Parsed<Expr> {
        let (least, most) = match name {
            "length" | "srand" | "fflush" => (0, 1),
            "rand" => (0, 0),
            "substr" | "split" | "sub" | "gsub" => (2, 3),
            "index" | "match" | "atan2" => (2, 2),
            "sprintf" => (1, usize::MAX),
            _ => (1, 1),
        };
        if args.len() < least || args.len() > most {
            return self.fail(&format!("wrong number of arguments for {name}"));
        }
        let fits = match name {
            "split" => matches!(args[1], Expr::Var(_)),
            "sub" | "gsub" => args.get(2).is_none_or(is_lvalue),
            _ => true,
        };
        if !fits {
            return self.fail(&format!("wrong argument for {name}"));
        }
        Ok(Expr::Builtin(name, args))
    }
}
