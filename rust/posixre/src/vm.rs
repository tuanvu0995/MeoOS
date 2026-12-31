//! The tree compiled to a list of instructions, and the machine that runs all its threads side by side.

use crate::parse::{Assert, Class, Error, Named, Node};
use crate::{char_at, Match, GROUPS};
use alloc::vec::Vec;

/// Instructions a pattern may compile to. It bounds the memory of a match (about this many threads of
/// `2 * GROUPS` words) and, with the length of the text, its time.
const MAX_INSTRUCTIONS: usize = 4000;

#[derive(Clone, Copy)]
enum Instruction {
    Char(u32),
    Any,
    Class(u32),
    Assert(Assert),
    /// Go on at both; the first is preferred.
    Split(u32, u32),
    Jump(u32),
    Save(u32),
    Match,
}

pub struct Program {
    code: Vec<Instruction>,
    classes: Vec<Class>,
    ignore_case: bool,
    /// Every match starts with this ASCII byte: the text in between can be skipped.
    first: Option<u8>,
    /// Every match starts at byte 0.
    anchored: bool,
}

fn fold(c: u32) -> u32 {
    char::from_u32(c).map_or(c, |c| c.to_lowercase().next().unwrap_or(c) as u32)
}

fn other_case(c: u32) -> u32 {
    char::from_u32(c).map_or(c, |ch| {
        let lower = ch.to_lowercase().next().unwrap_or(ch);
        if lower != ch {
            lower as u32
        } else {
            ch.to_uppercase().next().unwrap_or(ch) as u32
        }
    })
}

struct Compiler {
    program: Program,
}

impl Compiler {
    fn emit(&mut self, instruction: Instruction) -> Result<usize, Error> {
        if self.program.code.len() >= MAX_INSTRUCTIONS {
            return Err(Error::TooBig);
        }
        self.program.code.push(instruction);
        Ok(self.program.code.len() - 1)
    }

    fn here(&self) -> u32 {
        self.program.code.len() as u32
    }

    fn node(&mut self, node: &mut Node) -> Result<(), Error> {
        match node {
            Node::Empty => {}
            Node::Char(c) => {
                let c = if self.program.ignore_case { fold(*c) } else { *c };
                self.emit(Instruction::Char(c))?;
            }
            Node::Any => {
                self.emit(Instruction::Any)?;
            }
            Node::Class(class) => {
                // a repeated node is compiled several times: its class is moved out once and then shared
                let index = if class.named.is_empty() && class.ranges.len() == 1 && class.ranges[0].0 == u32::MAX {
                    class.ranges[0].1
                } else {
                    let index = self.program.classes.len() as u32;
                    self.program.classes.push(core::mem::take(class));
                    class.ranges.push((u32::MAX, index));
                    index
                };
                self.emit(Instruction::Class(index))?;
            }
            Node::Assert(a) => {
                self.emit(Instruction::Assert(*a))?;
            }
            Node::Group(group, inner) => {
                let slot = (*group < GROUPS).then_some(*group as u32 * 2);
                if let Some(slot) = slot {
                    self.emit(Instruction::Save(slot))?;
                }
                self.node(inner)?;
                if let Some(slot) = slot {
                    self.emit(Instruction::Save(slot + 1))?;
                }
            }
            Node::Concat(items) => {
                for item in items {
                    self.node(item)?;
                }
            }
            Node::Alternate(branches) => {
                let mut jumps = Vec::new();
                let last = branches.len() - 1;
                for (i, branch) in branches.iter_mut().enumerate() {
                    if i == last {
                        self.node(branch)?;
                        break;
                    }
                    let split = self.emit(Instruction::Jump(0))?;
                    self.node(branch)?;
                    jumps.push(self.emit(Instruction::Jump(0))?);
                    self.program.code[split] = Instruction::Split(split as u32 + 1, self.here());
                }
                for jump in jumps {
                    self.program.code[jump] = Instruction::Jump(self.here());
                }
            }
            Node::Repeat(inner, min, max) => {
                let start = self.program.code.len();
                for _ in 0..*min {
                    self.node(inner)?;
                    if self.program.code.len() == start {
                        return Ok(()); // repeating nothing
                    }
                }
                match max {
                    None => {
                        let split = self.emit(Instruction::Jump(0))?;
                        self.node(inner)?;
                        self.emit(Instruction::Jump(split as u32))?;
                        self.program.code[split] = Instruction::Split(split as u32 + 1, self.here());
                    }
                    Some(max) => {
                        let mut splits = Vec::new();
                        for _ in *min..*max {
                            splits.push(self.emit(Instruction::Jump(0))?);
                            self.node(inner)?;
                        }
                        for split in splits {
                            self.program.code[split] = Instruction::Split(split as u32 + 1, self.here());
                        }
                    }
                }
            }
        }
        Ok(())
    }
}

pub fn compile(mut tree: Node, ignore_case: bool) -> Result<Program, Error> {
    let program = Program { code: Vec::new(), classes: Vec::new(), ignore_case, first: None, anchored: false };
    let mut c = Compiler { program };
    c.emit(Instruction::Save(0))?;
    c.node(&mut tree)?;
    c.emit(Instruction::Save(1))?;
    c.emit(Instruction::Match)?;
    let mut program = c.program;
    match program.code.get(1) {
        Some(&Instruction::Char(ch)) if ch < 0x80 && !ignore_case => program.first = Some(ch as u8),
        Some(Instruction::Assert(Assert::LineStart)) => program.anchored = true,
        _ => {}
    }
    Ok(program)
}

fn holds(assert: Assert, text: &[u8], at: usize) -> bool {
    let word = |c: Option<u32>| c.is_some_and(|c| Named::Word.contains(c));
    let before = || {
        let mut start = at.checked_sub(1)?;
        while start > 0 && at - start < 4 && text[start] & 0xc0 == 0x80 {
            start -= 1;
        }
        char_at(text, start).map(|(c, _)| c)
    };
    let after = || char_at(text, at).map(|(c, _)| c);
    match assert {
        Assert::LineStart => at == 0,
        Assert::LineEnd => at == text.len(),
        Assert::WordBoundary => word(before()) != word(after()),
        Assert::NotWordBoundary => word(before()) == word(after()),
        Assert::WordStart => !word(before()) && word(after()),
        Assert::WordEnd => word(before()) && !word(after()),
    }
}

type Slots = [usize; 2 * GROUPS];

/// The threads that wait for the next character, at most one per instruction, the preferred ones first.
struct Threads {
    list: Vec<(u32, Slots)>,
    /// The step in which an instruction was last entered.
    seen: Vec<usize>,
    step: usize,
}

impl Threads {
    fn new(size: usize) -> Threads {
        Threads { list: Vec::new(), seen: alloc::vec![0; size], step: 1 }
    }

    fn clear(&mut self) {
        self.list.clear();
        self.step += 1;
    }

    /// Follows everything that consumes no character from `pc`. A stack of its own, so that a large pattern
    /// cannot overflow the program's.
    fn add(&mut self, program: &Program, stack: &mut Vec<(u32, Slots)>, pc: u32, slots: Slots, text: &[u8], at: usize) {
        stack.push((pc, slots));
        while let Some((pc, mut slots)) = stack.pop() {
            if self.seen[pc as usize] == self.step {
                continue;
            }
            self.seen[pc as usize] = self.step;
            match program.code[pc as usize] {
                Instruction::Jump(to) => stack.push((to, slots)),
                Instruction::Split(a, b) => {
                    stack.push((b, slots));
                    stack.push((a, slots)); // popped first
                }
                Instruction::Save(slot) => {
                    slots[slot as usize] = at;
                    stack.push((pc + 1, slots));
                }
                Instruction::Assert(a) => {
                    if holds(a, text, at) {
                        stack.push((pc + 1, slots));
                    }
                }
                _ => self.list.push((pc, slots)),
            }
        }
    }
}

pub fn run(program: &Program, text: &[u8], from: usize) -> Option<Match> {
    if from > text.len() || (program.anchored && from > 0) {
        return None;
    }
    let size = program.code.len();
    let (mut now, mut next) = (Threads::new(size), Threads::new(size));
    let mut stack = Vec::new();
    let mut found: Option<Slots> = None;
    let mut at = from;
    let empty: Slots = [usize::MAX; 2 * GROUPS];
    now.add(program, &mut stack, 0, empty, text, at);
    loop {
        let current = char_at(text, at);
        let (c, width) = current.unwrap_or((0, 1));
        next.clear();
        for i in 0..now.list.len() {
            let (pc, slots) = now.list[i];
            // a thread that started further right than the match cannot give a better one
            if found.is_some_and(|f| slots[0] > f[0]) {
                continue;
            }
            let takes = match program.code[pc as usize] {
                Instruction::Match => {
                    if found.is_none_or(|f| slots[0] < f[0] || (slots[0] == f[0] && slots[1] > f[1])) {
                        found = Some(slots);
                    }
                    false
                }
                _ if current.is_none() => false,
                Instruction::Char(want) => c == want || (program.ignore_case && fold(c) == want),
                Instruction::Any => true,
                Instruction::Class(index) => {
                    let class = &program.classes[index as usize];
                    let inside = class.contains(c) || (program.ignore_case && class.contains(other_case(c)));
                    inside != class.negated
                }
                _ => false,
            };
            if takes {
                next.add(program, &mut stack, pc + 1, slots, text, at + width);
            }
        }
        if current.is_none() {
            break;
        }
        at += width;
        if found.is_none() && !program.anchored {
            if let (Some(byte), true) = (program.first, next.list.is_empty()) {
                // nothing is under way: go straight to the next place where a match can start
                at += text[at..].iter().position(|&b| b == byte)?;
            }
            next.add(program, &mut stack, 0, empty, text, at); // behind the older threads: they started first
        }
        core::mem::swap(&mut now, &mut next);
        if now.list.is_empty() && (found.is_some() || program.anchored) {
            break;
        }
    }
    found.map(|slots| Match { slots })
}
