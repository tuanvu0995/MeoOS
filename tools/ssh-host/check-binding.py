#!/usr/bin/env python3
"""Compare the Rust binding of the SSH library (sdk/rust/meokit/src/ssh.rs) with sdk/include/ssh.h.

Every `ssh_*` function the binding declares must exist in the header with the same number of
parameters, and the constants the binding repeats must have the header's values. Structure layouts are
compared by the host test program itself (`rclient layout`, tools/ssh-host/layout.c). Exit status 1 and
one line per difference when something drifted. Run by tools/ssh-host/run.py."""
import os, re, sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
header = open(os.path.join(ROOT, "sdk", "include", "ssh.h")).read()
rust = open(os.path.join(ROOT, "sdk", "rust", "meokit", "src", "ssh.rs")).read()
problems = []


def params(text):
    text = text.strip()
    if text in ("", "void"):
        return 0
    depth, n = 0, 1
    for ch in text:
        depth += ch in "(<[" 
        depth -= ch in ")>]"
        n += ch == "," and depth == 0
    return n


c_funcs = {m.group(1): params(m.group(2)) for m in re.finditer(r"\b(ssh_\w+)\(([^;{]*)\)\s*;", re.sub(r"/\*.*?\*/", "", header, flags=re.S))}
block = rust[rust.index('extern "C" {'):]
block = block[:block.index("\n}")]
for m in re.finditer(r"fn (ssh_\w+)\((.*?)\)(?: -> [^;]+)?;", block, flags=re.S):
    name, n = m.group(1), params(m.group(2))
    if name not in c_funcs:
        problems.append(f"{name}: declared in ssh.rs, not in sdk/include/ssh.h")
    elif c_funcs[name] != n:
        problems.append(f"{name}: {n} parameters in ssh.rs, {c_funcs[name]} in sdk/include/ssh.h")

defines = dict(re.findall(r"#define\s+(SSH_\w+)\s+\(?([0-9A-Za-z_ +\-]+?)\)?\s*(?:/\*|$)", header, flags=re.M))
enums = {}
for body in re.findall(r"enum\s*\{([^}]*)\}", header):
    value = -1
    for item in body.split(","):
        item = item.strip()
        if not item:
            continue
        if "=" in item:
            item, v = [x.strip() for x in item.split("=")]
            value = int(v, 0)
        else:
            value += 1
        enums[item] = value


def c_value(name):
    if name in enums:
        return enums[name]
    expr = defines[name]
    for other in sorted(defines, key=len, reverse=True):
        expr = re.sub(r"\b%s\b" % other, "(%s)" % defines[other], expr)
    return eval(expr, {"__builtins__": {}})      # noqa: S307  (arithmetic on the header's own numbers)


for name, c_name in (("SSH_IN_MAX", None), ("SSH_OUT_MAX", None), ("SSH_KEXINIT_MAX", None), ("SSH_CHANNELS", None),
                     ("CHAN_WRITE", "SSH_CHAN_WRITE"), ("SSH_FP_MAX", None), ("SSH_KEY_LINE_MAX", None),
                     ("PRIVKEY_MAX", "SSH_PRIVKEY_MAX"), ("SSH_CLIENT", None), ("SSH_CH_OPENING", None), ("SSH_CH_OPEN", None)):
    m = re.search(r"const %s: \w+ = ([^;]+);" % name, rust)
    want = c_value(c_name or name)
    expr = m.group(1) if m else ""
    for other in ("SSH_OUT_MAX",):
        expr = expr.replace(other, str(c_value(other)))
    got = eval(expr, {"__builtins__": {}}) if m else None      # noqa: S307
    if got != want:
        problems.append(f"{name}: {got} in ssh.rs, {want} in sdk/include/ssh.h")
for name, want in (("SSH_KEY_OK", 0), ("SSH_KEY_BAD", -1), ("SSH_KEY_ENCRYPTED", -2), ("SSH_KEY_TYPE", -3),
                   ("SSH_HOST_NEW", 0), ("SSH_HOST_MATCH", 1), ("SSH_HOST_CHANGED", -1)):
    if enums.get(name) != want:
        problems.append(f"{name} is {enums.get(name)} in sdk/include/ssh.h; ssh.rs expects {want} (parse_private_key, known_hosts_check)")

print("\n".join(problems) if problems else "binding matches sdk/include/ssh.h: %d functions" % len(re.findall(r"fn ssh_\w+\(", block)))
sys.exit(1 if problems else 0)
