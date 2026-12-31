#!/usr/bin/env python3
"""Functional test of the shell language and of every shell command, run inside QEMU over the serial console.

    tests/shell-commands.py [--kernel build-arm64/c3os.elf] [--log FILE] [-k TEXT]

Boots the kernel on a fresh private disk image, runs each command line below and compares what the
shell prints with the expected text (exact, or a regular expression for output that varies).
Prints one line per failure and a PASS/FAIL count; the exit status is 0 when everything passed.
The full transcript (command, actual output, verdict) is written to the log file.
"""
import argparse, os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_console import Console

CASES = []
def T(cmd, want):
    """exact output"""
    CASES.append((cmd, want, False))
def R(cmd, pattern):
    """output must match the regular expression (re.S, whole output)"""
    CASES.append((cmd, pattern, True))
SENFS_ONLY = set()
def S(cmd, want):
    """exact output, only where the disk is SenFS: littlefs has no shared blocks"""
    SENFS_ONLY.add(cmd)
    T(cmd, want)
def X(cmd, answers, pattern):
    """a command that asks questions: answers is a list of (prompt to wait for, line to type); then as R()"""
    CASES.append(((cmd, answers), pattern, True))

NOENT = 'No such file or directory'

# ---------------------------------------------------------------- setup
T('mkdir -p /tmp/t/sub/deep; cd /tmp/t; pwd', '/tmp/t\n')
T('echo -e "banana\\napple\\ncherry\\napple" > fruit.txt; cat fruit.txt', 'banana\napple\ncherry\napple\n')
T('seq 1 10 > n.txt; touch a.c b.c sub/x.c sub/deep/y.c .hidden', '')
T('printf "id:name:city\\n1:An:Hue\\n2:Binh:Hanoi\\n3:Chi:Hue\\n" > people.csv; wc -l people.csv', '4 people.csv\n')

# ---------------------------------------------------------------- shell language
T('echo one two   three', 'one two three\n')
T("echo 'single $HOME' \"double $USER\" back\\ slash", 'single $HOME double root back slash\n')
T('X=5; echo $X ${X}th $((X * 2 + 1))', '5 5th 11\n')
T('true; echo $?; false; echo $?', '0\n1\n')
T('true && echo yes || echo no; false && echo yes || echo no', 'yes\nno\n')
T('echo a; echo b ; echo c', 'a\nb\nc\n')
T('echo hello > out.txt; echo again >> out.txt; cat out.txt', 'hello\nagain\n')
T('wc -l < n.txt', '10\n')
T('wc -l < n.txt | cat; cat < n.txt | head -n 1', '10\n1\n')
T('sort -rn < n.txt | head -n 2', '10\n9\n')
T('tr a-z A-Z < fruit.txt > upper.txt; head -n 1 upper.txt', 'BANANA\n')
T('cat missing 2> err.txt; echo status=$?; cat err.txt', 'status=1\ncat: missing: %s\n' % NOENT)
T('cat missing 2>> err.txt; wc -l < err.txt', '2\n')
T('cat missing 2> /dev/null; echo status=$?', 'status=1\n')
T('cat missing n.txt > both.txt 2>&1; head -n 2 both.txt', 'cat: missing: %s\n1\n' % NOENT)
T('cat missing | wc -l', 'cat: missing: %s\n0\n' % NOENT)
T('cat missing 2>&1 | wc -l', '1\n')
T('echo to-stderr >&2 2> e2.txt; cat e2.txt', 'to-stderr\n')
T('echo a | cat | cat | cat | cat | cat | cat | wc -c', '2\n')
T('echo *.c', 'a.c b.c\n')
T('echo sub/*.c sub/*/*.c */x.c', 'sub/x.c sub/deep/y.c sub/x.c\n')
T('echo [ab].c ?.c [!a].c', 'a.c b.c a.c b.c b.c\n')
T('echo "*.c" \'*.c\' \\*.c nomatch*', '*.c *.c *.c nomatch*\n')
T('echo .h*', '.hidden\n')
T('echo /pro*/upt*', '/proc/uptime\n')
T('echo "lines: $(wc -l < n.txt)" `echo backquote`', 'lines: 10 backquote\n')
T('for f in $(ls *.c); do echo "[$f]"; done', '[a.c]\n[b.c]\n')
T('N=$(seq 3 | wc -l); echo $((N + 1))', '4\n')
T('echo $(echo $(echo nested))', 'nested\n')
T('echo ~ ~/docs', '/root /root/docs\n')
T('if [ -f n.txt ]; then echo file; else echo none; fi', 'file\n')
T('i=0; while [ $i -lt 3 ]; do i=$((i+1)); done; echo $i', '3\n')
T('i=0; while [ $i -lt 3 ]; do i=$((i+1)); done; echo $?', '0\n')
T('false; while false; do echo no; done; echo $?', '0\n')
T('for x in a; do false; done; echo $?', '1\n')
T('if false; then echo no; fi; echo $?', '0\n')
T('if true; then echo a; elif true; then echo b; else echo c; fi', 'a\n')
T('for x in a b; do for y in 1 2; do echo $x$y; done; done', 'a1\na2\nb1\nb2\n')
T('for x in a b; do echo $x; done', 'a\nb\n')
T('export GREETING=hi; env | grep GREETING; unset GREETING; echo "[$GREETING]"', 'GREETING=hi\n[]\n')
T("echo 'echo arg=$1 n=$#' > s.sh; sh s.sh first second", 'arg=first n=2\n')
T('E=1; export F=2; sh -c \'echo "[$E][$F]"\'; unset F', '[][2]\n')
T('G=old; G=new echo -n; echo $G; H=1 echo -n; echo "[$H]"', 'old\n[]\n')
T('echo $PATH; export PATH; sh -c \'echo $PATH\'', '/system/apps\n/system/apps\n')
T("sh -c 'echo from-c'", 'from-c\n')
T('if false; then echo a; elif true; then echo b; else echo c; fi', 'b\n')
T('i=3; until [ $i -eq 0 ]; do i=$((i-1)); done; echo $i', '0\n')
T('for x in 1 2 3 4; do if [ $x = 2 ]; then continue; fi; if [ $x = 4 ]; then break; fi; echo $x; done', '1\n3\n')
T('echo "a  b" | read L; echo "[$L]"', '[a  b]\n')
T("echo 'echo $# $1; shift; echo $# $1 $@' > s2.sh; sh s2.sh p q r", '3 p\n2 q q r\n')
T("echo 'V=sourced' > s3.sh; . s3.sh; echo $V; sh s3.sh nothing; set -- x y; echo $#", 'sourced\n2\n')
T('Q="a  b"; echo "$Q" \'$Q\' $Q | wc -c; echo "it\'s" \'say "hi"\' a\\"b', '13\nit\'s say "hi" a"b\n')
T('echo $((7 / 2)) $((7 % 2)) $((-(2 + 3) * 4))', '3 1 -20\n')
T('echo $((1 / 0))', '-sh: division by zero in $(( ))\n')
T('echo $((1 / ))', '-sh: arithmetic syntax error in $(( ))\n')
T('echo $UNSET_VARIABLE "[$UNSET_VARIABLE]" end', '[] end\n')
T('# only a comment', '')
T('echo before # comment after', 'before\n')
R('time true', r'real 0m0\.\d\d\ds\n')
R('history | tail -n 1', r'\s+\d+\s+history \| tail -n 1\n')

# ---------------------------------------------------------------- shell errors (the shell must survive each)
T('nosuchcommand', '-sh: nosuchcommand: command not found\n')
T('nosuchcommand; echo $?', '-sh: nosuchcommand: command not found\n127\n')
T('echo a | nosuchcommand; echo $?', '-sh: nosuchcommand: command not found\n127\n')
T("sh -c 'echo \"unterminated'", '-sh: syntax error: unexpected end of file\n')
T("sh -c 'echo $(echo unclosed'", '-sh: syntax error: unexpected end of file\n')
T('echo a |', "-sh: syntax error: empty command\n")
T('| echo a', "-sh: syntax error near unexpected token `|'\n")
T('echo a >', "-sh: syntax error near unexpected token `newline'\n")
T('cat < missing', '-sh: missing: %s\n' % NOENT)
T('cat < /tmp', '-sh: /tmp: Is a directory\n')
T('echo x > /nodir/file', '-sh: /nodir/file: %s\n' % NOENT)
T('echo ${X', '-sh: bad substitution: missing }\n')
T('echo $((1 +))', '-sh: arithmetic syntax error in $(( ))\n')
T('fi', "-sh: syntax error near unexpected token `fi'\n")
T('echo a | echo b | echo c | echo d | echo e | echo f | echo g | echo h | echo i', '-sh: too many pipe stages (max 8)\n')
T('cd /nodir; echo $?; pwd', '-sh: cd: /nodir: No such file or directory\n1\n/tmp/t\n')
T('sh missing.sh; echo $?', '-sh: missing.sh: %s\n1\n' % NOENT)
T('. missing.sh; echo $?', '-sh: missing.sh: %s\n1\n' % NOENT)
T("sh -c 'if true; then echo x'", '-sh: syntax error: unexpected end of file\n')
T('done', "-sh: syntax error near unexpected token `done'\n")
T('echo a && && echo b', '-sh: syntax error: empty command\n')
T('echo survived', 'survived\n')

# ---------------------------------------------------------------- files
R('ls', r'a\.c\s+b\.c\s+both\.txt.*upper\.txt\s*\n')
R('ls -la sub', r'd[rwx-]{9} 1 root\s+root\s+0 \.\n.*-rw-r--r-- 1 root\s+root\s+0 x\.c\n')
T('ls missing', 'ls: missing: %s\n' % NOENT)
T('ls -z', "usage: ls [-la] [path...]\n")
T('cat fruit.txt n.txt | wc -l', '14\n')
T('echo piped | cat - fruit.txt | head -n 2', 'piped\nbanana\n')
T('cat /tmp/t', 'cat: /tmp/t: Is a directory\n')
T('mkdir d1; mkdir d1; echo $?', 'mkdir: d1: File exists\n1\n')
T('mkdir -p d1/d2/d3; ls d1/d2', 'd3\n')
T('rmdir d1; echo $?', 'rmdir: d1: Directory not empty\n1\n')
T('rmdir d1/d2/d3; ls d1/d2 | wc -l', '0\n')
T('touch d1/f; rm d1; echo $?', 'rm: d1: Is a directory\n1\n')
T('rm -r d1; ls d1', 'ls: d1: %s\n' % NOENT)
T('rm missing; echo $?; rm -f missing; echo $?', 'rm: missing: %s\n1\n0\n' % NOENT)
T('cp fruit.txt copy.txt; cat copy.txt | wc -c', '26\n')
T('cp fruit.txt fruit.txt', "cp: 'fruit.txt' and 'fruit.txt' are the same file\n")
T('cp missing x', 'cp: missing: %s\n' % NOENT)
T('cp sub subcopy', "cp: -r not specified; omitting directory 'sub'\n")
T('cp -r sub subcopy; ls subcopy subcopy/deep', 'subcopy:\ndeep  x.c\nsubcopy/deep:\ny.c\n')
T('ls subcopy | cat', 'deep\nx.c\n')
T('cp -r sub sub/inside', "cp: cannot copy a directory, 'sub', into itself, 'sub/inside'\n")
T('mkdir dest; cp a.c b.c dest; ls dest', 'a.c  b.c\n')
T('cp a.c b.c n.txt', "cp: target 'n.txt' is not a directory\n")
T('cp', 'usage: cp [-rn] <src...> <dst>\n')
T('cp fruit.txt c2.txt; echo x >> c2.txt; cat fruit.txt | wc -c; cat c2.txt | wc -c', '26\n28\n')
T('seq 1000 > c2.txt; cp fruit.txt c2.txt; sha256sum fruit.txt c2.txt | cut -c1-64 | uniq | wc -l', '1\n')
T('touch empty; cp empty empty2; cat empty2 | wc -c', '0\n')
T('cp -n fruit.txt c2.txt; echo $?', 'cp: c2.txt: File exists\n1\n')
T('cp /proc/uptime up.txt; grep -c . up.txt', '1\n')          # not a file of the disk: read and written
T('mv copy.txt moved.txt; ls copy.txt moved.txt', 'ls: copy.txt: %s\nmoved.txt\n' % NOENT)
T('mv moved.txt upper.txt dest; ls dest', 'a.c  b.c  moved.txt  upper.txt\n')
T('mv missing x', 'mv: missing: %s\n' % NOENT)
T('touch new.txt; test -f new.txt && echo made', 'made\n')
R('stat n.txt', r'  File: /tmp/t/n\.txt\n  Size: 21\tType: regular file\nAccess: \(0644/-rw-r--r--\).*\n')
T('stat missing', 'stat: missing: %s\n' % NOENT)
R('df', r'Filesystem\s+1K-blocks\s+Used Available Use% Mounted on\ndisk0\s+\d+\s+\d+\s+\d+\s+\d+% /\n.*')
R('du -s /tmp/t', r'\s*\d+\s+/tmp/t\n')
T('find sub -name "*.c"', 'sub/deep/y.c\nsub/x.c\n')
T('basename /usr/lib/libc.so .so; basename dir/; dirname /usr/lib/libc.so; dirname file; dirname /', 'libc\ndir\n/usr/lib\n.\n/\n')
T('basename', 'usage: basename <path> [suffix]\n')
T('chmod 600 n.txt; ls -l n.txt | cut -c1-10; chmod 644 n.txt', '-rw-------\n')
T('which ls grep xargs nosuch; echo $?', '/bin/ls\n/system/apps/grep\nxargs: shell builtin\n1\n')
T('G=$(which grep); $G -c apple fruit.txt', '2\n')            # one program, several names
T('which taskmgr', '/system/apps/taskmgr\n')

# ---------------------------------------------------------------- text tools
T('echo -n no-newline; echo', 'no-newline\n')
T('echo -e "tab\\there\\x41"', 'tab\thereA\n')
T('printf "%5d|%-5s|%05d|%x|%c|%%\\n" 42 ab 7 255 xyz', '   42|ab   |00007|ff|x|%\n')
T('printf "%s-%s\\n" a b c d', 'a-b\nc-d\n')
T('printf "%d\\n" abc', 'printf: abc: invalid number\n0\n')
T('printf', 'usage: printf <format> [arg...]\n')
T('head -n 3 n.txt; head -2 n.txt; head -c 4 n.txt', '1\n2\n3\n1\n2\n1\n2\n')
T('tail -n 2 n.txt; tail -3 n.txt | head -n 1; tail -c 3 n.txt', '9\n10\n8\n10\n')
T('seq 100000 | tail -n 1', '100000\n')
T('head -n 1 fruit.txt n.txt', '==> fruit.txt <==\nbanana\n\n==> n.txt <==\n1\n')
T('head -n x n.txt', "head: invalid number: 'x'\nusage: head [-n N] [-c N] [file...]\n")
T('head missing', 'head: missing: %s\n' % NOENT)
T('tail', "tail: no input: name a file, or use a pipe or '< file'\n")
T('wc fruit.txt', '      4       4      26 fruit.txt\n')
T('wc -l fruit.txt n.txt', '4 fruit.txt\n10 n.txt\n14 total\n')
T('wc -c fruit.txt; echo "a b  c" | wc -w', '26 fruit.txt\n3\n')
T('wc missing', 'wc: missing: %s\n' % NOENT)
T('grep an fruit.txt', 'banana\n')
T('grep -n apple fruit.txt', '2:apple\n4:apple\n')
T('grep -c apple fruit.txt; grep -v apple fruit.txt', '2\nbanana\ncherry\n')
T('grep -i APPLE fruit.txt | wc -l', '2\n')
T('grep "^b" fruit.txt; grep "y$" fruit.txt; grep "^a.*e$" fruit.txt | wc -l', 'banana\ncherry\n2\n')
T('grep "[bc]" fruit.txt; grep "an*a" fruit.txt', 'banana\ncherry\nbanana\n')
T('grep -E "ap+le|x" fruit.txt | wc -l; grep -E "^.?h" fruit.txt', '2\ncherry\n')
T('grep -F "a.c" fruit.txt; echo $?', '1\n')
T('grep apple fruit.txt n.txt', 'fruit.txt:apple\nfruit.txt:apple\n')
T('grep -l 1 fruit.txt n.txt; grep -q banana fruit.txt; echo $?', 'n.txt\n0\n')
T('echo Hue > sub/c.txt; grep -r Hue sub people.csv', 'sub/c.txt:Hue\npeople.csv:1:An:Hue\npeople.csv:3:Chi:Hue\n')
T('grep nomatch fruit.txt; echo $?', '1\n')
T('grep x missing; echo $?', 'grep: missing: %s\n2\n' % NOENT)
T('grep', 'grep: usage: grep [-EFHLchilnoqrsvwx] [-A n] [-B n] [-C n] [-m n] [-e pattern] [-f file] [pattern] [file...]\n')
T('grep -z x n.txt', 'grep: unknown option -z\n')
T('seq 20000 | grep -c 7', '6878\n')
T('sort fruit.txt', 'apple\napple\nbanana\ncherry\n')
T('sort -r fruit.txt | head -n 1; sort -u fruit.txt | wc -l', 'cherry\n3\n')
T('sort -u fruit.txt; sort -ru fruit.txt', 'apple\nbanana\ncherry\ncherry\nbanana\napple\n')
# -u: equal is what -n, -f or -k compare, and the first such line of the input is the one kept
T('printf "10\\n010\\n9\\n9\\n" | sort -nu; printf "10\\n010\\n9\\n" | sort -rnu', '9\n10\n10\n9\n')
T('printf "b\\nA\\na\\nB\\n" | sort -fu; printf "b\\nA\\na\\nB\\n" | sort -rfu', 'A\nb\nb\nA\n')
T('printf "a:2\\nb:1\\nc:2\\n" | sort -t : -k 2n -u; printf "a:2\\na:1\\na:2\\n" | sort -t : -u', 'b:1\na:2\na:1\na:2\n')
T('printf "10\\n9\\n100\\n-1\\n" | sort -n', '-1\n9\n10\n100\n')
T('seq 3000 | sort -rn | head -n 2; seq 3000 | sort | head -n 2', '3000\n2999\n1\n10\n')
T('sort fruit.txt n.txt | wc -l', '14\n')
T('sort missing; echo $?', 'sort: missing: %s\n2\n' % NOENT)
T('sort', "sort: no input: name a file, or use a pipe or '< file'\n")
T('sort fruit.txt | uniq; sort fruit.txt | uniq -c', 'apple\nbanana\ncherry\n      2 apple\n      1 banana\n      1 cherry\n')
T('sort fruit.txt | uniq -d; sort fruit.txt | uniq -u', 'apple\nbanana\ncherry\n')
T('cut -d: -f2 people.csv', 'name\nAn\nBinh\nChi\n')
T('cut -d: -f1,3 people.csv | tail -n 1; cut -d: -f2- people.csv | head -n 1', '3:Hue\nname:city\n')
T('cut -c1-3 fruit.txt | head -n 2; echo abcdef | cut -c2,4-', 'ban\napp\nbdef\n')
T('echo nodelim | cut -d: -f2; echo nodelim | cut -s -d: -f2', 'nodelim\n')
T('cut -f0 n.txt', "cut: invalid list '0' (like 1,3-5,7-; at most 16 parts)\n")
T('cut n.txt', 'cut: give one of -f LIST, -c LIST, -b LIST\n')
T('echo hello world | tr a-z A-Z; echo hello | tr -d l; echo aabbcc | tr -s ab', 'HELLO WORLD\nheo\nabcc\n')
T('echo "a b" | tr " " "\\n"; echo Hello123 | tr -cd "[:digit:]\\n"; echo abc | tr "[:lower:]" "[:upper:]"', 'a\nb\n123\nABC\n')
T('tr a', 'usage: tr [-cds] <set1> [set2]\n')
T('echo x | tr z-a b', 'tr: invalid set (ranges like a-z, escapes like \\n, classes like [:upper:])\n')
T('seq 3 | tee t1.txt t2.txt | wc -l; cat t1.txt t2.txt | wc -l; echo more | tee -a t1.txt > /dev/null; wc -l < t1.txt', '3\n6\n4\n')
T('echo x | tee /nodir/f', 'tee: /nodir/f: %s\nx\n' % NOENT)
T('seq 5 | xargs; seq 5 | xargs -n 2 echo n:', '1 2 3 4 5\nn: 1 2\nn: 3 4\nn: 5\n')
T('ls *.c | xargs wc -c', '0 a.c\n0 b.c\n0 total\n')
T('echo a | xargs nosuch; echo $?', '-sh: nosuch: command not found\n127\n')
T('seq 3; seq 2 4; seq 10 -5 0; seq -s , 3', '1\n2\n3\n2\n3\n4\n10\n5\n0\n1,2,3\n')
T('seq; seq a', "usage: seq [-s sep] [first [step]] <last>\nseq: invalid number: 'a'\n")
T('yes | head -n 2; yes no | head -n 1', 'y\ny\nno\n')
T('echo hello | xxd; echo hello | xxd -p', '00000000: 6865 6c6c 6f0a                           hello.\n68656c6c6f0a\n')
T('echo hello | hexdump -C', '00000000  68 65 6c 6c 6f 0a                                 |hello.|\n00000006\n')
T('seq 1000 | hexdump -n 4 | head -n 1 | cut -c1-21', '00000000  31 0a 32 0a\n')
T('hexdump missing', 'hexdump: missing: %s\n' % NOENT)
R('sha256sum fruit.txt', r'[0-9a-f]{64}  fruit\.txt\n')

# ---------------------------------------------------------------- UTF-8 at the prompt and in file names
E, MARK, BS = '\u00e9', '\u0301', '\x7f'            # e with acute (2 bytes), combining acute, the backspace key
VN = 't\u00e0i-li\u1ec7u'                          # precomposed Vietnamese letters (2 and 3 bytes)
T('echo caf' + E + ' ' + VN, 'caf' + E + ' ' + VN + '\n')
T('touch caf' + E + '.txt ' + VN + '.txt; ls caf* t*u.txt | cat', 'caf' + E + '.txt\n' + VN + '.txt\n')
T('echo caf?.txt caf[\u00e0-\u00ff].txt caf[!e].txt t?i-li?u.txt', ('caf' + E + '.txt ') * 3 + VN + '.txt\n')
T('find . -name "caf?.txt"', './caf' + E + '.txt\n')
T('ls | grep -c ' + E + '; rm caf' + E + '.txt ' + VN + '.txt; ls caf* 2>&1 | wc -l', '1\n1\n')
T('echo x' + E + BS + 'y; echo x' + E + BS + BS + 'y', 'xy\ny\n')                    # backspace removes the whole character
T('echo xe' + MARK + BS + 'y; echo e' + MARK + 'z', 'xy\ne' + MARK + 'z\n')          # a letter and its combining mark go together
T('echo \u4e2d' + BS + 'ok \u4e2d', 'ok \u4e2d\n')                                # a wide character
T(b'echo a\xffb\xc3c\x80d', 'abcd\n')              # invalid byte, unfinished sequence, stray continuation: dropped, the keys after them stay
T(b'echo \xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80ok', 'ok\n')    # overlong form, surrogate, above U+10FFFF
T('echo 0123456789' + E, '0123456789' + E + '\n')    # the console sends 16 bytes at a time: this character arrives in two pieces
T('echo ' + 'a' * 249 + E, 'a' * 249 + '\n')         # 254 bytes typed: the 2-byte character does not fit in 255 and is refused whole
# in-line editing at the prompt (the serial console has no known width: the line is taken not to wrap)
LEFT, RIGHT, HOME, END, DEL = '\x1b[D', '\x1b[C', '\x1b[H', '\x1b[F', '\x1b[3~'
T('echo ac' + LEFT + 'b', 'abc\n')                                         # insert in the middle
T('echo abc' + LEFT * 2 + BS + RIGHT + 'X' + RIGHT * 5 + 'Y', 'bXcY\n')    # left, backspace, right; right stops at the end
T('cho end' + HOME + 'e' + END + '!', 'end!\n')
T('cho end' + '\x01' + 'e' + '\x05' + '!', 'end!\n')                       # Ctrl-A, Ctrl-E
T('cho end' + '\x1b[1~' + 'e' + '\x1b[4~' + '!', 'end!\n')                 # home and end as ESC [ 1 ~ and ESC [ 4 ~
T('cho end' + '\x1bOH' + 'e' + '\x1bOF' + '!', 'end!\n')                   # ... and as ESC O H, ESC O F
T('echo ac' + '\x1bOD' + 'b' + '\x1bOC' + 'd', 'abcd\n')                   # application cursor keys
T('echo abXc' + LEFT * 2 + DEL + END + 'd', 'abcd\n')                      # Delete removes the character under the cursor
T('echo abXc' + LEFT * 2 + '\x04' + END + 'd', 'abcd\n')                   # Ctrl-D on a line with text does the same
T('echo one two three' + '\x17' + 'four', 'one two four\n')                # Ctrl-W
T('echo keep this  gone ' + '\x17' + '\x17' + 'that', 'keep that\n')
T('echo keep CUT' + LEFT * 3 + '\x0b', 'keep\n')                           # Ctrl-K
T('echo caf' + E + 'X' + LEFT * 2 + BS + END + 'Y', 'ca' + E + 'XY\n')     # left moves over a whole 2-byte character
T('echo ae' + MARK + 'z' + LEFT * 2 + 'X', 'aXe' + MARK + 'z\n')           # ... and over a letter with its combining mark
T('echo a\u4e2db' + LEFT * 2 + DEL, 'ab\n')                               # Delete removes a wide character whole
T('echo first-line', 'first-line\n')
T('\x1b[A' + HOME + DEL * 5 + 'echo again: ', 'again: first-line\n')        # history recall, then edit at the start
T('echo ab\x1b[Zc\x1b[5~d', 'abcd\n')                                      # unknown sequences are read over whole
T('echo ac\x1b[1;5Db', 'abc\n')                                            # a modifier is read over: Ctrl-Left is Left
T('echo still-typing', 'still-typing\n')

# ---------------------------------------------------------------- test / [
T('test -f n.txt && echo f; test -d sub && echo d; test -e missing || echo none; [ -s n.txt ] && echo s', 'f\nd\nnone\ns\n')
T('[ abc = abc ] && echo eq; [ abc != abd ] && echo ne; [ 5 -gt 3 ] && echo gt; [ ! -f sub ] && echo notfile', 'eq\nne\ngt\nnotfile\n')
T('[ 1 -eq x ]; echo $?', 'test: integer expression expected\n2\n')
T('[ -f n.txt; echo $?', '[: missing ]\n2\n')

# ---------------------------------------------------------------- system
T('rm; echo $?', 'usage: rm [-rf] <path...>\n2\n')
T('rm -x n.txt; mkdir; rmdir; touch; stat; mv a.c', 'usage: rm [-rf] <path...>\nusage: mkdir [-p] [-m mode] <dir...>\nusage: rmdir <dir...>\nusage: touch <file...>\nusage: stat <path...>\nusage: mv [-n] <src...> <dst>\n')
T('sort -z n.txt; uniq -z; wc -z; tee -z; xxd -z', "sort: invalid option -- 'z'\nusage: sort [-rnfu] [-t c] [-k f[,f]] [-o file] [file...]\nuniq: invalid option -- 'z'\nusage: uniq [-cdu] [file]\nwc: invalid option -- 'z'\nusage: wc [-lwc] [file...]\ntee: invalid option -- 'z'\nusage: tee [-a] [file...]\nxxd: invalid option -- 'z'\nusage: xxd [-p] [-l N] [file]\n")
T('tail -n; cut -d', "tail: invalid number: ''\nusage: tail [-f] [-n [+]N] [-c N] [file...]\ncut: option requires an argument -- 'd'\nusage: cut -f LIST [-d C] [-s] | -c LIST [file...]\n")
T('sleep; sleep x; uname -z; free -z; echo $?', 'usage: sleep <seconds>\nusage: sleep <seconds>\nusage: uname [-a|-s|-n|-r|-v|-m]\nusage: free [-b]\n2\n')
T('uname -s; uname -n; uname -m; free -b | wc -l', 'MeoOS\nmeoos\narm64\n2\n')
T('pwd; cd sub; pwd; cd ..; cd; pwd; cd /tmp/t', '/tmp/t\n/tmp/t/sub\n/root\n')
R('uname -a', r'MeoOS meoos \S+ #1 .* arm64 .*\n')
T('uname; whoami; hostname; id | cut -d" " -f1', 'MeoOS\nroot\nmeoos\nuid=0(root)\n')
R('uptime', r'.*up .*\d+ tasks\n')
R('free', r'\s+total\s+used\s+free\s+largest\nMem:\s+\d+\s+\d+\s+\d+\s+\d+\n')
R('ps', r'\s+PID\s+UID PRI S\s+STACK\s+TIME COMMAND\n.*\bsh\n.*')
R('sleep 3 & ps | grep sleep', r'\[\d+\]\n.*sleep\n')
R('sleep 5 &', r'\[\d+\]\n')
T('kill 99; echo $?', 'kill: (99) - No such process\n1\n')
T('kill', 'usage: kill [-9] <pid>\n')
R('sleep 0.3; cat /proc/uptime', r'\d+\.\d+ \d+\.\d+\n')
R('date -s "2026-12-24 10:00:00"', r'.*2026\n')
T('date -u | cut -d" " -f1-3,5-', 'Thu Dec 24 UTC 2026\n')
R('date', r'Thu Dec 24 \d\d:\d\d:\d\d \S+ 2026\n')
T('true; echo $?; false; echo $?', '0\n1\n')
R('env', r'USER=root\nHOME=/root\nPWD=/tmp/t\n.*')
R('help | grep -c .', r'\d\d+\n')
R('dmesg | head -n 1', r'.*MeoOS.*\n|\n')
T('clear | xxd -p', '1b5b324a1b5b48\n')

# ---------------------------------------------------------------- larger data, limits, robustness
T('seq 200000 | wc', ' 200000  200000 1288895\n')
T('seq 200000 > big.txt; sort -rn big.txt | head -n 1; grep -c 99999 big.txt; wc -c big.txt', '200000\n2\n1288895 big.txt\n')
T('cp big.txt big2.txt; sha256sum big.txt big2.txt | cut -c1-64 | uniq | wc -l', '1\n')
T('echo tail >> big2.txt; cat big.txt | wc -c; cat big2.txt | wc -c', '1288895\n1288900\n')
# a copy of 1.2 MB that takes less than 256 KB shares the blocks of its source
S('sync; A=$(df | grep disk0 | awk \'{print $3}\'); cp big.txt shared.txt; sync; B=$(df | grep disk0 | awk \'{print $3}\'); '
  'test $((B - A)) -lt 256 && echo shared || echo "used $((B - A)) KB"; rm shared.txt', 'shared\n')
T('cat big.txt | cat | tr 0-9 a-j | cut -c1 | sort -u | wc -l', '9\n')
T('touch g01 g02 g03 g04 g05 g06 g07 g08 g09 g10 g11 g12 g13 g14 g15 g16 g17 g18 g19 g20; echo g* | wc -w', '20\n')
T('echo $(seq 1000) | wc -w', '-sh: command substitution: output too long (max 2048 bytes)\n')
T('echo $(seq 300) | wc -w', "-sh: too many words in one command\n")
# limits are errors, never silent cuts
T('sha256sum g* g* | wc -l', '40\n')
T('seq -s x 200 | read RLONG; echo "$? [$RLONG]"', '-sh: read: line too long (max 255 characters)\n1 []\n')
T('mkdir -p w/1/2/3/4/5/6; echo w/*/*/*/*/*/*', 'w/1/2/3/4/5/6\n')
T('echo */*/*/*/*/*/*; echo $?', '-sh: wildcard: too many path components with wildcards in one word\n2\n')
R('tail -n 20000 big.txt > /dev/null; echo $?', r'tail: big\.txt: only the last \d+ bytes are kept; the output starts later than asked\n1\n')
T('tail -n 4000 big.txt | wc -l', '4000\n')
T('mkdir -p dd/1/2/3/4/5/6/7/8/9/10/11/12; find dd -name zz; echo $?', '0\n')
R('du -s dd; echo $?', r'du: /tmp/t/dd/1/2/3/4/5/6/7/8/9/10/11/12: directories nested too deeply \(max 12 levels\), not entered\n\s+\d+\s+/tmp/t/dd\n1\n')
T('echo still alive', 'still alive\n')
X('passwd', [('New password: ', 'secret-pw-1'), ('Retype new password: ', 'secret-pw-1')],
  r'New password: \nRetype new password: \npasswd: password updated successfully\n')
T('history | grep -c "secret-pw-[1]"', '0\n')
T('cd /tmp; rm -rf /tmp/t; ls /tmp/t', 'ls: /tmp/t: %s\n' % NOENT)
R('free', r'\s+total\s+used\s+free\s+largest\nMem:\s+\d+\s+\d+\s+\d+\s+\d+\n')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--kernel', default='build-arm64/c3os.elf')
    ap.add_argument('--log', default='build-arm64/shell-commands.log')
    ap.add_argument('-k', default='', help='only run command lines containing this text (setup lines always run)')
    a = ap.parse_args()
    disk = os.path.join(os.path.dirname(a.log) or '.', 'shell-commands-disk.img')
    if os.path.exists(disk):
        os.remove(disk)
    c = Console(a.kernel, disk, log=a.log + '.console')
    passed, failed = 0, []
    with open(a.log, 'w') as log:
        try:
            c.login()
            senfs = 'littlefs' not in c.run('mount')[0]
            for n, (cmd, want, is_re) in enumerate(CASES):
                answers = []
                if isinstance(cmd, tuple):
                    cmd, answers = cmd
                raw, cmd = cmd, cmd if isinstance(cmd, str) else repr(cmd)     # bytes: typed as they are
                if a.k and a.k not in cmd and n >= 4:
                    continue
                if not senfs and cmd in SENFS_ONLY:
                    continue
                try:
                    out, _ = c.run(raw, 120, answers)
                except TimeoutError as e:
                    out = '<<timeout>> ' + str(e)
                    c.send('\x03')
                ok = re.fullmatch(want, out, re.S) is not None if is_re else out == want
                log.write('$ %s\n%s[%s]\n\n' % (cmd, out, 'PASS' if ok else 'FAIL: expected %s%r' % ('regex ' if is_re else '', want)))
                if ok:
                    passed += 1
                else:
                    failed.append(cmd)
                    print('FAIL: %s\n  expected%s: %r\n  actual:   %r' % (cmd, ' (regex)' if is_re else '', want, out))
        finally:
            c.close()
            os.remove(disk)
        summary = '%d passed, %d failed, %d total' % (passed, len(failed), passed + len(failed))
        log.write(summary + '\n')
    print(summary)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
