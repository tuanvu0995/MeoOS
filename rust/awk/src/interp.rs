//! Runs a parsed program.

use crate::ast::*;
use crate::format::{characters, format, prefix_bytes};
use crate::io::{Os, Reader, Write};
use crate::value::{number_text, Value};
use alloc::boxed::Box;
use alloc::collections::BTreeMap;
use alloc::format as text;
use alloc::rc::Rc;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use core::cell::RefCell;
use posixre::{char_at, Regex};

/// The deepest chain of calls of functions; each level uses the stack of the program.
const MAX_CALLS: usize = 200;
/// The largest number of fields of a record.
const MAX_FIELDS: usize = 1 << 20;
const MAX_STRING: usize = 16 * 1024 * 1024;
/// How many expressions made from strings are kept compiled.
const CACHED: usize = 64;
const OUT_BUFFER: usize = 32 * 1024;

type Array = Rc<RefCell<BTreeMap<Rc<[u8]>, Value>>>;

#[derive(Clone, Default)]
pub enum Slot {
    /// Not used yet: it becomes what the first use makes of it.
    #[default]
    Untyped,
    Scalar(Value),
    Array(Array),
}

/// Why execution leaves the normal way.
pub enum Stop {
    Next,
    NextFile,
    /// The status given to `exit`, if one was.
    Exit(Option<i32>),
    Error(String),
}

enum Flow {
    Normal,
    Break,
    Continue,
    Return(Value),
}

type Result<T> = core::result::Result<T, Stop>;

fn error<T>(message: impl Into<String>) -> Result<T> {
    Err(Stop::Error(message.into()))
}

#[derive(Default)]
struct Record {
    line: Rc<[u8]>,
    fields: Vec<Value>,
    split: bool,
    /// A field changed: `line` is to be made from the fields.
    stale: bool,
    /// FS as it was when the line was read.
    separator: Rc<[u8]>,
}

pub struct Interpreter<'a> {
    program: &'a Program,
    os: &'a mut dyn Os,
    globals: Vec<Slot>,
    locals: Vec<Slot>,
    /// How many of `locals` are those of the function that runs.
    frame: usize,
    record: Record,
    out: Vec<u8>,
    stdout: Box<dyn Write>,
    outputs: BTreeMap<Rc<[u8]>, Box<dyn Write>>,
    inputs: BTreeMap<Rc<[u8]>, Reader>,
    /// The operand in ARGV that is read, and its reader.
    operand: usize,
    main: Option<Reader>,
    had_file: bool,
    cache: BTreeMap<Vec<u8>, Rc<Regex>>,
    ranges: Vec<bool>,
    random: u64,
    seed: f64,
    depth: usize,
    status: i32,
}

/// The fields of `line`, separated as `separator` says (the value of FS).
fn split(line: &[u8], separator: &[u8], regex: Option<&Regex>) -> Vec<Value> {
    let mut fields = Vec::new();
    if line.is_empty() {
        return fields;
    }
    if let Some(regex) = regex {
        let (mut start, mut from) = (0, 0);
        while from <= line.len() && fields.len() < MAX_FIELDS {
            let Some(m) = regex.find_at(line, from) else { break };
            if m.start() == m.end() {
                // an empty match separates nothing
                from = m.start() + char_at(line, m.start()).map_or(1, |(_, n)| n);
                continue;
            }
            fields.push(Value::input(&line[start..m.start()]));
            start = m.end();
            from = m.end();
        }
        fields.push(Value::input(&line[start..]));
    } else if separator == b" " {
        let blank = |b: &u8| matches!(b, b' ' | b'\t' | b'\n');
        fields.extend(line.split(blank).filter(|f| !f.is_empty()).take(MAX_FIELDS).map(Value::input));
    } else if separator.is_empty() {
        let mut at = 0;
        while let Some((_, length)) = char_at(line, at) {
            fields.push(Value::input(&line[at..at + length]));
            at += length;
        }
    } else {
        fields.extend(line.split(|&b| b == separator[0]).take(MAX_FIELDS).map(Value::input));
    }
    fields
}

/// Whether FS is to be used as a regular expression: one character stands for itself.
fn is_pattern(separator: &[u8]) -> bool {
    char_at(separator, 0).is_some_and(|(_, n)| n < separator.len())
}

/// The replacement of `sub` and `gsub`: `&` is the match, `\&` an `&`, `\\` a backslash.
fn replacement(out: &mut Vec<u8>, template: &[u8], matched: &[u8]) {
    let mut i = 0;
    while i < template.len() {
        match template[i] {
            b'&' => out.extend_from_slice(matched),
            b'\\' if matches!(template.get(i + 1), Some(b'&' | b'\\')) => {
                i += 1;
                out.push(template[i]);
            }
            b => out.push(b),
        }
        i += 1;
    }
}

impl<'a> Interpreter<'a> {
    pub fn new(program: &'a Program, os: &'a mut dyn Os) -> Interpreter<'a> {
        let mut globals = alloc::vec![Slot::Untyped; program.globals.len()];
        let mut set = |i: usize, v: Value| globals[i] = Slot::Scalar(v);
        for (i, s) in [(FS, " "), (RS, "\n"), (OFS, " "), (ORS, "\n"), (SUBSEP, "\x1c"), (FILENAME, "")] {
            set(i, Value::text(s.as_bytes()));
        }
        for i in [CONVFMT, OFMT] {
            set(i, Value::text(b"%.6g"));
        }
        for (i, n) in [(NR, 0.0), (FNR, 0.0), (RSTART, 0.0), (RLENGTH, -1.0), (ARGC, 0.0)] {
            set(i, Value::Num(n));
        }
        globals[ARGV] = Slot::Array(Array::default());
        globals[ENVIRON] = Slot::Array(Array::default());
        let stdout = os.stdout();
        Interpreter {
            program,
            os,
            globals,
            locals: Vec::new(),
            frame: 0,
            record: Record::default(),
            out: Vec::new(),
            stdout,
            outputs: BTreeMap::new(),
            inputs: BTreeMap::new(),
            operand: 0,
            main: None,
            had_file: false,
            cache: BTreeMap::new(),
            ranges: alloc::vec![false; program.rules.len()],
            random: 0x9e37_79b9_7f4a_7c15,
            seed: 0.0,
            depth: 0,
            status: 0,
        }
    }

    /// ARGV and ARGC: the program's name and the operands.
    pub fn arguments(&mut self, operands: &[String]) {
        let Slot::Array(argv) = &self.globals[ARGV] else { return };
        for (i, a) in core::iter::once("awk").chain(operands.iter().map(String::as_str)).enumerate() {
            argv.borrow_mut().insert(i.to_string().into_bytes().into(), Value::input(a.as_bytes()));
        }
        self.globals[ARGC] = Slot::Scalar(Value::Num((operands.len() + 1) as f64));
        // the whole environment cannot be listed; a script gets the usual names
        let Slot::Array(environment) = &self.globals[ENVIRON] else { return };
        for name in ["HOME", "PATH", "USER", "SHELL", "PWD", "TERM", "LANG"] {
            if let Some(value) = self.os.env(name) {
                environment.borrow_mut().insert(name.as_bytes().into(), Value::input(value.as_bytes()));
            }
        }
    }

    /// `name=value` from `-v` or between the files.
    pub fn assign_text(&mut self, assignment: &str) -> bool {
        let Some((name, value)) = assignment.split_once('=') else { return false };
        let valid = name.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_')
            && name.chars().all(|c| c.is_ascii_alphanumeric() || c == '_');
        if !valid {
            return false;
        }
        if let Some(i) = self.program.globals.iter().position(|g| g == name) {
            if !matches!(self.globals[i], Slot::Array(_)) {
                let value = Value::input(&crate::lex::unescape(value.as_bytes()));
                let _ = self.set_variable(Var::Global(i), value);
            }
        }
        true
    }

    /// The whole run; the exit status.
    pub fn run(mut self) -> i32 {
        let result = self.run_program();
        let failed = match result {
            Ok(()) => None,
            Err(Stop::Error(message)) => Some(message),
            Err(_) => Some(String::from("next cannot be used here")),
        };
        let flushed = self.flush();
        self.outputs.clear();
        if let Some(message) = failed {
            self.complain(&message);
            return 2;
        }
        if !flushed && self.status == 0 {
            return 2;
        }
        self.status
    }

    fn complain(&mut self, message: &str) {
        let line = text!("awk: {message}\n");
        let _ = self.os.stderr().write(line.as_bytes());
    }

    fn run_program(&mut self) -> Result<()> {
        let program = self.program;
        let mut exited = false;
        for statement in &program.begin {
            match self.execute(statement) {
                Err(Stop::Exit(status)) => {
                    self.status = status.unwrap_or(self.status);
                    exited = true;
                    break;
                }
                other => other.map(|_| ())?,
            }
        }
        if !exited && !(program.rules.is_empty() && program.end.is_empty()) {
            match self.records() {
                Err(Stop::Exit(status)) => self.status = status.unwrap_or(self.status),
                other => other?,
            }
        }
        for statement in &program.end {
            match self.execute(statement) {
                Err(Stop::Exit(status)) => {
                    self.status = status.unwrap_or(self.status);
                    break;
                }
                other => other.map(|_| ())?,
            }
        }
        Ok(())
    }

    fn records(&mut self) -> Result<()> {
        while let Some(line) = self.next_record()? {
            self.set_record(line);
            match self.rules() {
                Err(Stop::Next) => {}
                Err(Stop::NextFile) => self.main = None,
                other => other?,
            }
        }
        Ok(())
    }

    fn rules(&mut self) -> Result<()> {
        let program = self.program;
        for (i, rule) in program.rules.iter().enumerate() {
            let applies = match &rule.pattern {
                Pattern::Always => true,
                Pattern::Expr(e) => self.evaluate(e)?.truth(),
                Pattern::Range(from, to) => {
                    let started = self.ranges[i] || self.evaluate(from)?.truth();
                    if started {
                        self.ranges[i] = !self.evaluate(to)?.truth();
                    }
                    started
                }
            };
            if !applies {
                continue;
            }
            match &rule.action {
                Some(action) => {
                    self.execute(action)?;
                }
                None => {
                    let mut line = self.line().to_vec();
                    line.extend_from_slice(&self.special(ORS));
                    self.print_out(&line)?;
                }
            }
        }
        Ok(())
    }

    // ---- input ----

    /// The next record of the files of ARGV (or of the input), counted in NR and FNR.
    fn next_record(&mut self) -> Result<Option<Vec<u8>>> {
        loop {
            if let Some(reader) = self.main.as_mut() {
                let separator = match &self.globals[RS] {
                    Slot::Scalar(v) => v.string(b"%.6g"),
                    _ => [].into(),
                };
                if let Some(line) = reader.next(&separator).map_err(Stop::Error)? {
                    self.count(NR);
                    self.count(FNR);
                    return Ok(Some(line));
                }
                self.main = None;
            }
            self.operand += 1;
            let (count, operand) = self.operand_at(self.operand);
            if self.operand >= count {
                if self.had_file {
                    return Ok(None);
                }
                self.had_file = true;
                self.open_main("-")?;
                continue;
            }
            let Some(operand) = operand else { continue };
            if operand.is_empty() || self.assign_text(&operand) {
                continue;
            }
            self.had_file = true;
            self.open_main(&operand)?;
        }
    }

    fn operand_at(&mut self, i: usize) -> (usize, Option<String>) {
        let count = match &self.globals[ARGC] {
            Slot::Scalar(v) => v.number() as usize,
            _ => 0,
        };
        let Slot::Array(argv) = &self.globals[ARGV] else { return (count, None) };
        let value = argv.borrow().get(i.to_string().as_bytes()).map(|v| v.string(b"%.6g"));
        (count, value.map(|v| String::from_utf8_lossy(&v).into_owned()))
    }

    fn open_main(&mut self, path: &str) -> Result<()> {
        let stream = if path == "-" || path == "/dev/stdin" {
            self.os.stdin()
        } else {
            self.os.open(path).map_err(|e| Stop::Error(text!("can't open {path}: {e}")))?
        };
        self.main = Some(Reader::new(stream));
        self.globals[FILENAME] = Slot::Scalar(Value::input(path.as_bytes()));
        self.globals[FNR] = Slot::Scalar(Value::Num(0.0));
        Ok(())
    }

    fn count(&mut self, special: usize) {
        if let Slot::Scalar(v) = &mut self.globals[special] {
            *v = Value::Num(v.number() + 1.0);
        }
    }

    /// `getline`: 1 for a record, 0 at the end, -1 for a file that cannot be read.
    fn getline(&mut self, target: Option<&Expr>, file: Option<&Expr>) -> Result<Value> {
        let line = match file {
            None => self.next_record()?,
            Some(file) => {
                let name = self.string(file)?;
                if !self.inputs.contains_key(&name) {
                    let path = String::from_utf8_lossy(&name).into_owned();
                    let stream = if path == "-" || path == "/dev/stdin" { Ok(self.os.stdin()) } else { self.os.open(&path) };
                    match stream {
                        Ok(s) => self.inputs.insert(name.clone(), Reader::new(s)),
                        Err(_) => return Ok(Value::Num(-1.0)),
                    };
                }
                let separator = self.special(RS);
                match self.inputs.get_mut(&name).map(|r| r.next(&separator)) {
                    Some(Ok(line)) => line,
                    _ => return Ok(Value::Num(-1.0)),
                }
            }
        };
        let Some(line) = line else { return Ok(Value::Num(0.0)) };
        match target {
            Some(target) => self.assign(target, Value::input(&line))?,
            None => self.set_record(line),
        }
        Ok(Value::Num(1.0))
    }

    // ---- the record and its fields ----

    fn set_record(&mut self, line: Vec<u8>) {
        self.record.separator = self.special(FS);
        self.record.line = line.into();
        self.record.split = false;
        self.record.stale = false;
    }

    fn line(&mut self) -> Rc<[u8]> {
        if self.record.stale {
            let separator = self.special(OFS);
            let convert = self.special(CONVFMT);
            let fields: Vec<Rc<[u8]>> = self.record.fields.iter().map(|f| f.string(&convert)).collect();
            self.record.line = fields.join(&separator[..]).into();
            self.record.stale = false;
        }
        self.record.line.clone()
    }

    fn split_record(&mut self) -> Result<()> {
        if self.record.split {
            return Ok(());
        }
        let separator = self.record.separator.clone();
        let regex = if is_pattern(&separator) { Some(self.compile(&separator)?) } else { None };
        // in paragraph mode a line end separates fields too
        let paragraphs = self.special(RS).is_empty();
        self.record.fields = if paragraphs && regex.is_none() && separator.len() == 1 && &separator[..] != b" " {
            let lines: Vec<u8> = self.record.line.iter().map(|&b| if b == b'\n' { separator[0] } else { b }).collect();
            split(&lines, &separator, None)
        } else {
            split(&self.record.line, &separator, regex.as_deref())
        };
        self.record.split = true;
        Ok(())
    }

    fn field_number(&mut self, index: &Expr) -> Result<usize> {
        let n = self.evaluate(index)?.number();
        if !(0.0..MAX_FIELDS as f64).contains(&n) {
            return error("field number out of range");
        }
        Ok(n as usize)
    }

    fn set_field(&mut self, n: usize, value: Value) -> Result<()> {
        if n == 0 {
            let convert = self.special(CONVFMT);
            self.set_record(value.string(&convert).to_vec());
            // $0 assigned keeps being compared as the value was
            return Ok(());
        }
        self.split_record()?;
        if n > self.record.fields.len() {
            self.record.fields.resize(n, Value::Input([].into()));
        }
        self.record.fields[n - 1] = value;
        self.record.stale = true;
        self.line();
        Ok(())
    }

    // ---- variables ----

    fn slot(&mut self, var: Var) -> &mut Slot {
        match var {
            Var::Global(i) => &mut self.globals[i],
            Var::Local(i) => {
                let base = self.locals.len() - self.frame;
                &mut self.locals[base + i]
            }
        }
    }

    /// The value of a special variable as a string.
    fn special(&mut self, i: usize) -> Rc<[u8]> {
        match &self.globals[i] {
            Slot::Scalar(v) => v.string(b"%.6g"),
            _ => [].into(),
        }
    }

    fn name_of(&self, var: Var) -> &str {
        match var {
            Var::Global(i) => &self.program.globals[i],
            Var::Local(_) => "a parameter",
        }
    }

    fn get_variable(&mut self, var: Var) -> Result<Value> {
        if var == Var::Global(NF) {
            self.split_record()?;
            return Ok(Value::Num(self.record.fields.len() as f64));
        }
        match self.slot(var) {
            Slot::Scalar(v) => Ok(v.clone()),
            Slot::Untyped => Ok(Value::Unset),
            Slot::Array(_) => error(text!("{} is an array", self.name_of(var))),
        }
    }

    fn set_variable(&mut self, var: Var, value: Value) -> Result<()> {
        if var == Var::Global(NF) {
            let n = value.number();
            if !(0.0..MAX_FIELDS as f64).contains(&n) {
                return error("NF out of range");
            }
            self.split_record()?;
            self.record.fields.resize(n as usize, Value::Input([].into()));
            self.record.stale = true;
            self.line();
            return Ok(());
        }
        if matches!(self.slot(var), Slot::Array(_)) {
            return error(text!("{} is an array", self.name_of(var)));
        }
        *self.slot(var) = Slot::Scalar(value);
        Ok(())
    }

    fn array(&mut self, var: Var) -> Result<Array> {
        let slot = self.slot(var);
        if let Slot::Untyped = slot {
            *slot = Slot::Array(Array::default());
        }
        match slot {
            Slot::Array(a) => Ok(a.clone()),
            _ => error(text!("{} is not an array", self.name_of(var))),
        }
    }

    fn key(&mut self, index: &[Expr]) -> Result<Rc<[u8]>> {
        if let [one] = index {
            return self.string(one);
        }
        let mut key = Vec::new();
        for (i, e) in index.iter().enumerate() {
            if i > 0 {
                key.extend_from_slice(&self.special(SUBSEP));
            }
            key.extend_from_slice(&self.string(e)?);
        }
        Ok(key.into())
    }

    fn assign(&mut self, target: &Expr, value: Value) -> Result<()> {
        match target {
            Expr::Var(v) => self.set_variable(*v, value),
            Expr::Field(index) => {
                let n = self.field_number(index)?;
                self.set_field(n, value)
            }
            Expr::Element(array, index) => {
                let key = self.key(index)?;
                self.array(*array)?.borrow_mut().insert(key, value);
                Ok(())
            }
            _ => error("this cannot be assigned to"),
        }
    }

    /// Reads a target and writes the value `change` makes of it, evaluating its index once.
    fn update(&mut self, target: &Expr, change: impl FnOnce(Value) -> Result<(Value, Value)>) -> Result<Value> {
        match target {
            Expr::Field(index) => {
                let n = self.field_number(index)?;
                let (new, result) = change(self.field(n)?)?;
                self.set_field(n, new)?;
                Ok(result)
            }
            Expr::Element(array, index) => {
                let key = self.key(index)?;
                let array = self.array(*array)?;
                let old = array.borrow().get(&key).cloned().unwrap_or_default();
                let (new, result) = change(old)?;
                array.borrow_mut().insert(key, new);
                Ok(result)
            }
            Expr::Var(v) => {
                let (new, result) = change(self.get_variable(*v)?)?;
                self.set_variable(*v, new)?;
                Ok(result)
            }
            _ => error("this cannot be assigned to"),
        }
    }

    fn field(&mut self, n: usize) -> Result<Value> {
        if n == 0 {
            return Ok(Value::Input(self.line()));
        }
        self.split_record()?;
        Ok(self.record.fields.get(n - 1).cloned().unwrap_or(Value::Str([].into())))
    }

    // ---- statements ----

    fn execute(&mut self, statement: &Stmt) -> Result<Flow> {
        match statement {
            Stmt::Expr(e) => {
                self.evaluate(e)?;
            }
            Stmt::Print(formatted, args, redirect) => self.print(*formatted, args, redirect.as_ref())?,
            Stmt::If(condition, then, other) => {
                if self.evaluate(condition)?.truth() {
                    return self.execute(then);
                }
                if let Some(other) = other {
                    return self.execute(other);
                }
            }
            Stmt::While(condition, body) => {
                while self.evaluate(condition)?.truth() {
                    match self.execute(body)? {
                        Flow::Break => break,
                        Flow::Return(v) => return Ok(Flow::Return(v)),
                        _ => {}
                    }
                }
            }
            Stmt::DoWhile(body, condition) => loop {
                match self.execute(body)? {
                    Flow::Break => break,
                    Flow::Return(v) => return Ok(Flow::Return(v)),
                    _ => {}
                }
                if !self.evaluate(condition)?.truth() {
                    break;
                }
            },
            Stmt::For(init, condition, step, body) => {
                if let Some(init) = init {
                    self.execute(init)?;
                }
                loop {
                    if let Some(c) = condition {
                        if !self.evaluate(c)?.truth() {
                            break;
                        }
                    }
                    match self.execute(body)? {
                        Flow::Break => break,
                        Flow::Return(v) => return Ok(Flow::Return(v)),
                        _ => {}
                    }
                    if let Some(step) = step {
                        self.execute(step)?;
                    }
                }
            }
            Stmt::ForIn(key, array, body) => {
                let keys: Vec<Rc<[u8]>> = self.array(*array)?.borrow().keys().cloned().collect();
                for k in keys {
                    self.set_variable(*key, Value::Input(k))?;
                    match self.execute(body)? {
                        Flow::Break => break,
                        Flow::Return(v) => return Ok(Flow::Return(v)),
                        _ => {}
                    }
                }
            }
            Stmt::Break => return Ok(Flow::Break),
            Stmt::Continue => return Ok(Flow::Continue),
            Stmt::Next => return Err(Stop::Next),
            Stmt::NextFile => return Err(Stop::NextFile),
            Stmt::Exit(value) => {
                let status = match value {
                    Some(e) => Some(self.evaluate(e)?.number() as i32),
                    None => None,
                };
                return Err(Stop::Exit(status));
            }
            Stmt::Return(value) => {
                let value = match value {
                    Some(e) => self.evaluate(e)?,
                    None => Value::Unset,
                };
                return Ok(Flow::Return(value));
            }
            Stmt::Delete(array, index) => match index {
                Some(index) => {
                    let key = self.key(index)?;
                    self.array(*array)?.borrow_mut().remove(&key);
                }
                None => self.array(*array)?.borrow_mut().clear(),
            },
            Stmt::Block(list) => {
                for s in list {
                    match self.execute(s)? {
                        Flow::Normal => {}
                        other => return Ok(other),
                    }
                }
            }
        }
        Ok(Flow::Normal)
    }

    // ---- output ----

    fn print(&mut self, formatted: bool, args: &[Expr], redirect: Option<&(bool, Expr)>) -> Result<()> {
        let mut line = Vec::new();
        if formatted {
            let mut values = Vec::new();
            for a in args {
                values.push(self.evaluate(a)?);
            }
            let convert = self.special(CONVFMT);
            let template = values[0].string(&convert);
            line = format(&template, &values[1..], &convert).map_err(Stop::Error)?;
        } else {
            let output_format = self.special(OFMT);
            if args.is_empty() {
                line.extend_from_slice(&self.line());
            }
            for (i, a) in args.iter().enumerate() {
                if i > 0 {
                    line.extend_from_slice(&self.special(OFS));
                }
                match self.evaluate(a)? {
                    Value::Num(n) => line.extend_from_slice(&number_text(n, &output_format)),
                    other => line.extend_from_slice(&other.string(&output_format)),
                }
            }
            line.extend_from_slice(&self.special(ORS));
        }
        let Some((append, file)) = redirect else { return self.print_out(&line) };
        let name = self.string(file)?;
        match &name[..] {
            b"/dev/stdout" | b"-" => return self.print_out(&line),
            b"/dev/stderr" => {
                self.flush();
                let _ = self.os.stderr().write(&line);
                return Ok(());
            }
            _ => {}
        }
        if !self.outputs.contains_key(&name) {
            let path = String::from_utf8_lossy(&name).into_owned();
            let file = self.os.create(&path, *append).map_err(|e| Stop::Error(text!("can't write {path}: {e}")))?;
            self.outputs.insert(name.clone(), file);
        }
        if let Some(out) = self.outputs.get_mut(&name) {
            out.write(&line).map_err(Stop::Error)?;
        }
        Ok(())
    }

    fn print_out(&mut self, data: &[u8]) -> Result<()> {
        self.out.extend_from_slice(data);
        if self.out.len() >= OUT_BUFFER && !self.flush() {
            return error("cannot write the output");
        }
        Ok(())
    }

    fn flush(&mut self) -> bool {
        let written = self.out.is_empty() || self.stdout.write(&self.out).is_ok();
        self.out.clear();
        written
    }

    // ---- expressions ----

    fn string(&mut self, e: &Expr) -> Result<Rc<[u8]>> {
        let value = self.evaluate(e)?;
        if let Value::Str(s) | Value::Input(s) = value {
            return Ok(s);
        }
        let convert = self.special(CONVFMT);
        Ok(value.string(&convert))
    }

    fn compile(&mut self, pattern: &[u8]) -> Result<Rc<Regex>> {
        if let Some(r) = self.cache.get(pattern) {
            return Ok(r.clone());
        }
        let source = String::from_utf8_lossy(pattern);
        let regex = Regex::new(&source, crate::parse::EXTENDED)
            .map_err(|e| Stop::Error(text!("/{source}/: {}", e.message())))?;
        if self.cache.len() >= CACHED {
            self.cache.clear();
        }
        let regex = Rc::new(regex);
        self.cache.insert(pattern.to_vec(), regex.clone());
        Ok(regex)
    }

    /// An expression used as a pattern: a literal, or the text of any other value.
    fn regex(&mut self, e: &Expr) -> Result<Rc<Regex>> {
        if let Expr::Regex(i) = e {
            return Ok(self.program.regexes[*i].clone());
        }
        let pattern = self.string(e)?;
        self.compile(&pattern)
    }

    fn arithmetic(op: char, a: f64, b: f64) -> Result<f64> {
        Ok(match op {
            '+' => a + b,
            '-' => a - b,
            '*' => a * b,
            '/' if b == 0.0 => return error("division by zero"),
            '/' => a / b,
            '%' if b == 0.0 => return error("division by zero"),
            '%' => libm::fmod(a, b),
            _ => libm::pow(a, b),
        })
    }

    fn evaluate(&mut self, e: &Expr) -> Result<Value> {
        let truth = |b: bool| Value::Num(f64::from(u8::from(b)));
        Ok(match e {
            Expr::Num(n) => Value::Num(*n),
            Expr::Str(s) => Value::Str(s.clone()),
            Expr::Regex(i) => {
                let line = self.line();
                truth(self.program.regexes[*i].is_match(&line))
            }
            Expr::Var(v) => self.get_variable(*v)?,
            Expr::Field(index) => {
                let n = self.field_number(index)?;
                self.field(n)?
            }
            Expr::Element(array, index) => {
                // reading an element makes it
                let key = self.key(index)?;
                let array = self.array(*array)?;
                let mut array = array.borrow_mut();
                array.entry(key).or_default().clone()
            }
            Expr::Assign(target, op, value) => {
                let value = self.evaluate(value)?;
                match op {
                    None => {
                        let value = match value {
                            Value::Unset => Value::Str([].into()),
                            v => v,
                        };
                        self.assign(target, value.clone())?;
                        value
                    }
                    Some(op) => self.update(target, |old| {
                        let new = Value::Num(Self::arithmetic(*op, old.number(), value.number())?);
                        Ok((new.clone(), new))
                    })?,
                }
            }
            Expr::Step(target, step, prefix) => self.update(target, |old| {
                let old = old.number();
                Ok((Value::Num(old + step), Value::Num(if *prefix { old + step } else { old })))
            })?,
            Expr::Negate(a) => Value::Num(-self.evaluate(a)?.number()),
            Expr::Plus(a) => Value::Num(self.evaluate(a)?.number()),
            Expr::Not(a) => truth(!self.evaluate(a)?.truth()),
            Expr::Arithmetic(op, a, b) => {
                let a = self.evaluate(a)?.number();
                let b = self.evaluate(b)?.number();
                Value::Num(Self::arithmetic(*op, a, b)?)
            }
            Expr::Concat(a, b) => {
                let a = self.string(a)?;
                let b = self.string(b)?;
                if a.len() + b.len() > MAX_STRING {
                    return error("string too long");
                }
                Value::Str([&a[..], &b[..]].concat().into())
            }
            Expr::And(a, b) => truth(self.evaluate(a)?.truth() && self.evaluate(b)?.truth()),
            Expr::Or(a, b) => truth(self.evaluate(a)?.truth() || self.evaluate(b)?.truth()),
            Expr::Compare(op, a, b) => {
                let a = self.evaluate(a)?;
                let b = self.evaluate(b)?;
                let convert = self.special(CONVFMT);
                let order = a.compare(&b, &convert);
                truth(match order {
                    None => *op == "!=",
                    Some(o) => match *op {
                        "<" => o.is_lt(),
                        "<=" => o.is_le(),
                        "==" => o.is_eq(),
                        "!=" => o.is_ne(),
                        ">=" => o.is_ge(),
                        _ => o.is_gt(),
                    },
                })
            }
            Expr::Match(a, pattern, negated) => {
                let text = self.string(a)?;
                let regex = self.regex(pattern)?;
                truth(regex.is_match(&text) != *negated)
            }
            Expr::In(index, array) => {
                let key = self.key(index)?;
                let found = self.array(*array)?.borrow().contains_key(&key);
                truth(found)
            }
            Expr::Condition(c, a, b) => {
                if self.evaluate(c)?.truth() {
                    self.evaluate(a)?
                } else {
                    self.evaluate(b)?
                }
            }
            Expr::Call(function, args) => self.call(*function, args)?,
            Expr::Builtin(name, args) => self.builtin(name, args)?,
            Expr::Getline(target, file) => self.getline(target.as_deref(), file.as_deref())?,
            Expr::List(_) => return error("a list in parentheses is only for 'in' and print"),
        })
    }

    fn call(&mut self, function: usize, args: &[Expr]) -> Result<Value> {
        let program = self.program;
        let f = &program.functions[function];
        if args.len() > f.params {
            return error(text!("{} called with too many arguments", f.name));
        }
        if self.depth >= MAX_CALLS {
            return error(text!("{}: too many nested calls", f.name));
        }
        // arrays are passed by reference, everything else by value
        let mut frame = Vec::with_capacity(f.params);
        let mut untyped: Vec<(usize, Var)> = Vec::new();
        for (i, a) in args.iter().enumerate() {
            frame.push(match a {
                Expr::Var(v) if *v != Var::Global(NF) => match self.slot(*v) {
                    Slot::Untyped => {
                        untyped.push((i, *v));
                        Slot::Untyped
                    }
                    other => other.clone(),
                },
                other => Slot::Scalar(self.evaluate(other)?),
            });
        }
        frame.resize(f.params, Slot::Untyped);
        let outer = core::mem::replace(&mut self.frame, f.params);
        self.locals.append(&mut frame);
        self.depth += 1;
        let result = self.execute(&f.body);
        self.depth -= 1;
        let frame = self.locals.split_off(self.locals.len() - f.params);
        self.frame = outer;
        // an unused variable that the function used as an array is that array now
        for (i, var) in untyped {
            if let Slot::Array(a) = &frame[i] {
                *self.slot(var) = Slot::Array(a.clone());
            }
        }
        Ok(match result? {
            Flow::Return(v) => v,
            _ => Value::Unset,
        })
    }

    fn builtin(&mut self, name: &str, args: &[Expr]) -> Result<Value> {
        let text_value = |s: Vec<u8>| Value::Str(s.into());
        let count = |n: usize| Value::Num(n as f64);
        Ok(match name {
            "length" => match args.first() {
                None => count(characters(&self.line())),
                Some(Expr::Var(v)) if matches!(self.slot(*v), Slot::Array(_)) => count(self.array(*v)?.borrow().len()),
                Some(e) => count(characters(&self.string(e)?)),
            },
            "index" => {
                let (s, t) = (self.string(&args[0])?, self.string(&args[1])?);
                let at = if t.is_empty() { Some(0) } else { s.windows(t.len()).position(|w| w == &t[..]) };
                count(at.map_or(0, |at| characters(&s[..at]) + 1))
            }
            "substr" => {
                let s = self.string(&args[0])?;
                let length = characters(&s) as f64;
                let start = libm::trunc(self.evaluate(&args[1])?.number()).max(1.0);
                let many = match args.get(2) {
                    Some(e) => libm::trunc(self.evaluate(e)?.number()),
                    None => length,
                };
                let end = (start + many).min(length + 1.0);
                if end > start {
                    let from = prefix_bytes(&s, start as usize - 1);
                    let to = prefix_bytes(&s, end as usize - 1);
                    text_value(s[from..to].to_vec())
                } else {
                    text_value(Vec::new())
                }
            }
            "split" => {
                let s = self.string(&args[0])?;
                let Expr::Var(target) = &args[1] else { return error("split needs an array") };
                let (separator, regex) = match args.get(2) {
                    Some(e @ Expr::Regex(_)) => ([].into(), Some(self.regex(e)?)),
                    other => {
                        let separator = match other {
                            Some(e) => self.string(e)?,
                            None => self.special(FS),
                        };
                        let regex = if is_pattern(&separator) { Some(self.compile(&separator)?) } else { None };
                        (separator, regex)
                    }
                };
                let parts = split(&s, &separator, regex.as_deref());
                let array = self.array(*target)?;
                let mut array = array.borrow_mut();
                array.clear();
                let n = parts.len();
                for (i, part) in parts.into_iter().enumerate() {
                    array.insert((i + 1).to_string().into_bytes().into(), part);
                }
                count(n)
            }
            "sub" | "gsub" => {
                let regex = self.regex(&args[0])?;
                let with = self.string(&args[1])?;
                let whole = Expr::Field(Box::new(Expr::Num(0.0)));
                let target = args.get(2).unwrap_or(&whole);
                let convert = self.special(CONVFMT);
                let global = name == "gsub";
                let mut changes = 0;
                let mut new = Value::Unset;
                self.update(target, |old| {
                    let line = old.string(&convert);
                    let mut found = regex.find_all(&line);
                    if !global {
                        found.truncate(1);
                    }
                    let mut out = Vec::new();
                    let mut copied = 0;
                    for m in &found {
                        out.extend_from_slice(&line[copied..m.start()]);
                        replacement(&mut out, &with, &line[m.start()..m.end()]);
                        copied = m.end();
                        if out.len() > MAX_STRING {
                            return error("string too long");
                        }
                    }
                    out.extend_from_slice(&line[copied..]);
                    changes = found.len();
                    new = if changes > 0 { Value::Str(out.into()) } else { old };
                    Ok((new.clone(), Value::Unset))
                })?;
                count(changes)
            }
            "match" => {
                let s = self.string(&args[0])?;
                let regex = self.regex(&args[1])?;
                let (start, length) = match regex.find(&s) {
                    Some(m) => {
                        let before = characters(&s[..m.start()]);
                        ((before + 1) as f64, characters(&s[m.start()..m.end()]) as f64)
                    }
                    None => (0.0, -1.0),
                };
                self.globals[RSTART] = Slot::Scalar(Value::Num(start));
                self.globals[RLENGTH] = Slot::Scalar(Value::Num(length));
                Value::Num(start)
            }
            "sprintf" => {
                let mut values = Vec::new();
                for a in args {
                    values.push(self.evaluate(a)?);
                }
                let convert = self.special(CONVFMT);
                let template = values[0].string(&convert);
                text_value(format(&template, &values[1..], &convert).map_err(Stop::Error)?)
            }
            "toupper" | "tolower" => {
                let s = self.string(&args[0])?;
                let s = String::from_utf8_lossy(&s);
                text_value(if name == "toupper" { s.to_uppercase() } else { s.to_lowercase() }.into_bytes())
            }
            "atan2" => {
                let y = self.evaluate(&args[0])?.number();
                let x = self.evaluate(&args[1])?.number();
                Value::Num(libm::atan2(y, x))
            }
            "sin" | "cos" | "exp" | "log" | "sqrt" | "int" => {
                let x = self.evaluate(&args[0])?.number();
                Value::Num(match name {
                    "sin" => libm::sin(x),
                    "cos" => libm::cos(x),
                    "exp" => libm::exp(x),
                    "log" => libm::log(x),
                    "sqrt" => libm::sqrt(x),
                    _ => libm::trunc(x),
                })
            }
            "rand" => {
                // xorshift64*
                self.random ^= self.random >> 12;
                self.random ^= self.random << 25;
                self.random ^= self.random >> 27;
                let bits = self.random.wrapping_mul(0x2545_F491_4F6C_DD1D) >> 11;
                Value::Num(bits as f64 / (1u64 << 53) as f64)
            }
            "srand" => {
                let seed = match args.first() {
                    Some(e) => self.evaluate(e)?.number(),
                    None => self.os.seconds() as f64,
                };
                let old = core::mem::replace(&mut self.seed, seed);
                self.random = (seed.to_bits() ^ 0x9e37_79b9_7f4a_7c15).max(1);
                Value::Num(old)
            }
            "close" => {
                let name = self.string(&args[0])?;
                let was_open = self.outputs.remove(&name).is_some() | self.inputs.remove(&name).is_some();
                Value::Num(if was_open { 0.0 } else { -1.0 })
            }
            "fflush" => Value::Num(if self.flush() { 0.0 } else { -1.0 }),
            "system" => return error("system() is not supported"),
            _ => return error("unknown function"),
        })
    }
}
