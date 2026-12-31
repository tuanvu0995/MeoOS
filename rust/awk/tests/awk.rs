use std::cell::RefCell;
use std::collections::HashMap;
use std::rc::Rc;

#[derive(Default, Clone)]
struct Disk {
    files: Rc<RefCell<HashMap<String, Vec<u8>>>>,
    out: Rc<RefCell<Vec<u8>>>,
    err: Rc<RefCell<Vec<u8>>>,
    input: Vec<u8>,
}

struct Source(Vec<u8>, usize);
impl awk::Read for Source {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        // small pieces, so that records cross reads
        let n = buf.len().min(7).min(self.0.len() - self.1);
        buf[..n].copy_from_slice(&self.0[self.1..self.1 + n]);
        self.1 += n;
        Ok(n)
    }
}
struct Sink(Rc<RefCell<Vec<u8>>>);
impl awk::Write for Sink {
    fn write(&mut self, data: &[u8]) -> Result<(), String> {
        self.0.borrow_mut().extend_from_slice(data);
        Ok(())
    }
}
struct FileSink(Disk, String);
impl awk::Write for FileSink {
    fn write(&mut self, data: &[u8]) -> Result<(), String> {
        self.0.files.borrow_mut().entry(self.1.clone()).or_default().extend_from_slice(data);
        Ok(())
    }
}

impl awk::Os for Disk {
    fn open(&mut self, path: &str) -> Result<Box<dyn awk::Read>, String> {
        let data = self.files.borrow().get(path).cloned().ok_or("no such file")?;
        Ok(Box::new(Source(data, 0)))
    }
    fn create(&mut self, path: &str, append: bool) -> Result<Box<dyn awk::Write>, String> {
        let mut files = self.files.borrow_mut();
        let file = files.entry(path.into()).or_default();
        if !append {
            file.clear();
        }
        Ok(Box::new(FileSink(self.clone(), path.into())))
    }
    fn stdin(&mut self) -> Box<dyn awk::Read> {
        Box::new(Source(self.input.clone(), 0))
    }
    fn stdout(&mut self) -> Box<dyn awk::Write> {
        Box::new(Sink(self.out.clone()))
    }
    fn stderr(&mut self) -> Box<dyn awk::Write> {
        Box::new(Sink(self.err.clone()))
    }
    fn env(&mut self, name: &str) -> Option<String> {
        (name == "HOME").then(|| "/root".into())
    }
    fn seconds(&mut self) -> u64 {
        1000
    }
}

fn awk(disk: &mut Disk, args: &[&str]) -> (i32, String) {
    disk.out.borrow_mut().clear();
    disk.err.borrow_mut().clear();
    let args: Vec<String> = args.iter().map(|a| a.to_string()).collect();
    let status = awk::run(disk, &args);
    (status, String::from_utf8_lossy(&disk.out.borrow()).into_owned())
}

const TEXT: &str = "alice 30 eng 1200.5\nbob 4 ops 900\ncarol 41 eng 1500\n\ndan 25 ops 1000.25\n  eve   7  qa 0\n";

/// The same program on the same text as the computer's awk.
#[test]
fn agrees_with_the_computers() {
    let programs: &[&str] = &[
        "{print}", "{print $1, $3}", "{print NR \": \" $0}", "NF", "NF == 0", "$2 > 10", "$2 > \"3\"", "/eng/", "!/eng/ {n++} END {print n}",
        "$1 ~ /^[a-c]/ {print $1}", "$1 !~ \"o\" {print $1}", "{s += $4} END {print s, s / NR}", "{$2 = $2 + 1; print}",
        "{$6 = \"x\"; print; print NF}", "{NF = 2; print}", "BEGIN {OFS = \":\"} {$1 = $1; print}", "{print $NF}",
        "{print length($0), length($1), length}", "{print substr($1, 2, 3), substr($1, 0, 2), substr($1, 3)}",
        "{print index($0, \"e\"), toupper($1), tolower(\"ABC\")}",
        "{n = split($0, a, /[ ]+/); print n, a[1], a[n]}", "{sub(/o/, \"0\"); print}", "{n = gsub(/[aeiou]/, \"<&>\"); print n, $0}",
        "{x = $1; gsub(/./, \"&\\\\&\", x); print x}", "{if (match($0, /[0-9]+\\.[0-9]+/)) print RSTART, RLENGTH, substr($0, RSTART, RLENGTH)}",
        "{printf \"%-6s|%5.1f|%03d|%x|%o|%c%c|%+d|%e|%g|%%\\n\", $1, $4, $2, $2, $2, $1, 65, $2, $4, $4 * 1000000}",
        "BEGIN {printf \"%.3s|%10s|%-10s|%*d|%.*f\\n\", \"abcdef\", \"r\", \"l\", 5, 42, 2, 3.14159}",
        "BEGIN {print 1/3, 2^10, 7%3, -2^2, 1e6, 1e16, 100000.5, 0.1+0.2, 3.0, -0.5}",
        "BEGIN {CONVFMT = \"%.2f\"; x = 3.14159; s = x \"\"; print s, x; OFMT = \"%.1f\"; print x, 17}",
        "BEGIN {print int(3.9), int(-3.9), sqrt(16), exp(1), log(10), sin(1), cos(1), atan2(1, 1)}",
        "BEGIN {x = \"10\"; y = \"9\"; print (x < y), (x + 0 < y + 0), (\"a\" < \"b\"), (2 == \"2.0\")}",
        "{ if ($2 < $4) print \"lt\"; else print \"ge\" }", "BEGIN {for (i = 0; i < 5; i++) { if (i == 1) continue; if (i == 3) break; print i }}",
        "BEGIN {i = 0; while (i < 3) i++; do i--; while (i > 0); print i}",
        "{c[$3] += $4} END {for (k in c) n++; print n, c[\"eng\"], c[\"ops\"], (\"qa\" in c), (\"x\" in c), length(c)}",
        "BEGIN {a[1,2] = 3; for (k in a) {split(k, p, SUBSEP); print p[1], p[2]}; print ((1,2) in a); delete a[1,2]; print length(a)}",
        "function f(n) { return n < 2 ? 1 : n * f(n - 1) } BEGIN {print f(6)}",
        "function fill(a, n,    i) { for (i = 1; i <= n; i++) a[i] = i * i } function sum(a,   k, s) { for (k in a) s += a[k]; return s } BEGIN { fill(q, 4); print sum(q), i + 0 }",
        "/bob/,/dan/ {print $1}", "NR == 2 {next} NR == 4 {exit} {print} END {print \"end\", NR}",
        "BEGIN {FS = \",\"} {print NF}", "BEGIN {FS = \"[0-9]+\"} {print $2}", "{print $1 > \"/dev/stderr\"; print $2}",
        "{ total[NR] = $1 } END { for (i = NR; i > 0; i--) printf \"%s \", total[i]; print \"\" }",
        "BEGIN { x = 5; x += 3; x -= 1; x *= 2; x /= 7; x ^= 3; x %= 5; print x, x++, ++x, x--, --x }",
        "{ i = 1; print $i, $(i+1), $i++, i }", "BEGIN { print \"a\\tb\\\\c\\\"d\" }", "BEGIN { print (1 ? \"y\" : \"n\"), !0, !\"\", !\"0\" }",
        "{ $1 = \"\"; print; print \"[\" $1 \"]\" }", "BEGIN { while ((getline line < \"a\") > 0) n++; close(\"a\"); print n }",
        "NR == 1 { getline; print $1, NR } ", "BEGIN { getline v; print v, NR, NF }", "BEGIN { split(\"b a c\", w); if (w[1] > w[2]) print \"gt\" }",
    ];
    let dir = std::env::temp_dir().join(format!("awk-test-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("a"), TEXT).unwrap();
    let mut wrong = Vec::new();
    for program in programs {
        let mut disk = Disk::default();
        disk.files.borrow_mut().insert("a".into(), TEXT.into());
        let (_, ours) = awk(&mut disk, &[program, "a"]);
        let theirs = std::process::Command::new("awk").args([program, "a"]).current_dir(&dir).output().unwrap();
        if theirs.status.success() && ours != String::from_utf8_lossy(&theirs.stdout) {
            let message = String::from_utf8_lossy(&disk.err.borrow()).into_owned();
            wrong.push(format!("{program}\n ours {ours:?} {message}\n theirs {:?}", String::from_utf8_lossy(&theirs.stdout)));
        }
    }
    std::fs::remove_dir_all(dir).unwrap();
    assert!(wrong.is_empty(), "{}", wrong.join("\n"));
}

#[test]
fn options_operands_and_files() {
    let mut d = Disk::default();
    d.files.borrow_mut().insert("p".into(), "# comment\n{ print pre $2 }\n".into());
    d.files.borrow_mut().insert("c".into(), "a:1\nb:2\n".into());
    d.input = b"x\ty\n".to_vec();
    assert_eq!(awk(&mut d, &["-F", ":", "-v", "pre=>", "-f", "p", "c"]).1, ">1\n>2\n");
    assert_eq!(awk(&mut d, &["-F:", "-f", "p", "pre=#", "c"]).1, "#1\n#2\n");
    assert_eq!(awk(&mut d, &["-Ft", "{print $2}"]).1, "y\n");
    assert_eq!(awk(&mut d, &["BEGIN {print ARGC, ARGV[1], ENVIRON[\"HOME\"]}", "c"]).1, "2 c /root\n");
    assert_eq!(awk(&mut d, &["FNR == 1 {print FILENAME, NR} {nextfile}", "c", "c"]).1, "c 1\nc 2\n");
    assert_eq!(awk(&mut d, &["{print > \"o\"} END {close(\"o\"); print \"more\" >> \"o\"}", "c"]).1, "");
    assert_eq!(d.files.borrow()["o"], b"a:1\nb:2\nmore\n");
    d.input = b"one\n\ntwo\nthree\n\n\nfour".to_vec();
    assert_eq!(awk(&mut d, &["BEGIN {RS = \"\"} {print NR \"=\" NF}"]).1, "1=1\n2=2\n3=1\n");
}

/// A program on MeoOS has a stack of 1 MB: the limits of nesting must hold within it. Debug builds need more
/// stack than the shipped one, so this is checked with `cargo test --release`.
#[test]
fn errors_and_limits() {
    let stack = if cfg!(debug_assertions) { 16 << 20 } else { 1 << 20 };
    std::thread::Builder::new().stack_size(stack).spawn(limits).unwrap().join().unwrap();
}

fn limits() {
    let mut d = Disk::default();
    for (program, status) in [
        ("{", 2),
        ("BEGIN { print 1/0 }", 2),
        ("BEGIN { x = }", 2),
        ("BEGIN { nothing(1) }", 2),
        ("BEGIN { a[1] = 1; a = 2 }", 2),
        ("function f() { f() } BEGIN { f() }", 2),
        ("BEGIN { system(\"ls\") }", 2),
        ("BEGIN { print \"x\" | \"sort\" }", 2),
        ("BEGIN { exit 3 }", 3),
        ("BEGIN { exit 3 } END { exit }", 3),
        ("END { exit 4 }", 4),
    ] {
        assert_eq!(awk(&mut d, &[program]).0, status, "{program}");
    }
    let deep = format!("BEGIN {{ x = {}1{} }}", "(".repeat(5000), ")".repeat(5000));
    assert_eq!(awk(&mut d, &[&deep]).0, 2);
    assert_eq!(awk(&mut d, &["{print}", "missing"]).0, 2);
}
