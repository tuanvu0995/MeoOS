//! The command lines of tar, gzip, zip and unzip. Pure functions, tested on a host: tools/arctool-test.sh.

extern crate alloc;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// The command line is wrong.
#[derive(Debug, PartialEq)]
pub struct Usage;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum TarMode {
    Create,
    Extract,
    List,
}

#[derive(Debug, PartialEq)]
pub struct Tar {
    pub mode: TarMode,
    /// `None` is the standard input or output.
    pub file: Option<String>,
    pub dir: Option<String>,
    pub gzip: bool,
    pub verbose: bool,
    pub names: Vec<String>,
}

#[derive(Debug, Default, PartialEq)]
pub struct Gzip {
    pub decompress: bool,
    pub to_stdout: bool,
    pub force: bool,
    pub keep: bool,
    pub files: Vec<String>,
}

#[derive(Debug, PartialEq)]
pub struct Zip {
    pub recurse: bool,
    pub archive: String,
    pub files: Vec<String>,
}

#[derive(Debug, PartialEq)]
pub struct Unzip {
    pub list: bool,
    pub overwrite: bool,
    pub dir: Option<String>,
    pub archive: String,
}

/// Splits `args` into options and operands. Options may be bundled (`-xzf`); one named in `valued` takes the rest
/// of its word, or the next argument. `-` is an operand and `--` ends the options.
fn split(
    args: &[String],
    valued: &str,
    mut option: impl FnMut(char, Option<String>) -> Result<(), Usage>,
) -> Result<Vec<String>, Usage> {
    let mut operands = Vec::new();
    let mut args = args.iter();
    while let Some(arg) = args.next() {
        if arg == "--" {
            operands.extend(args.by_ref().cloned());
        } else if let Some(flags) = arg.strip_prefix('-').filter(|f| !f.is_empty()) {
            for (i, flag) in flags.char_indices() {
                if !valued.contains(flag) {
                    option(flag, None)?;
                    continue;
                }
                let rest = &flags[i + flag.len_utf8()..];
                let value = if rest.is_empty() { args.next().ok_or(Usage)?.clone() } else { String::from(rest) };
                option(flag, Some(value))?;
                break;
            }
        } else {
            operands.push(arg.clone());
        }
    }
    Ok(operands)
}

/// The old form without a dash, `tar czf a.tar.gz dir`, written with dashes: values follow in the order of the
/// letters that take one.
fn with_dashes(args: &[String]) -> Vec<String> {
    let Some(first) = args.first().filter(|a| !a.starts_with('-')) else { return args.to_vec() };
    let mut rest = args[1..].iter();
    let mut out = Vec::new();
    for flag in first.chars() {
        out.push(format!("-{flag}"));
        if flag == 'f' || flag == 'C' {
            out.extend(rest.next().cloned());
        }
    }
    out.extend(rest.cloned());
    out
}

pub fn tar(args: &[String]) -> Result<Tar, Usage> {
    let (mut mode, mut file, mut dir, mut gzip, mut verbose) = (None, None, None, false, false);
    let names = split(&with_dashes(args), "fC", |flag, value| {
        let chosen = match flag {
            'c' => TarMode::Create,
            'x' => TarMode::Extract,
            't' => TarMode::List,
            'f' => {
                file = value.filter(|v| v != "-");
                return Ok(());
            }
            'C' => {
                dir = value;
                return Ok(());
            }
            'z' => {
                gzip = true;
                return Ok(());
            }
            'v' => {
                verbose = true;
                return Ok(());
            }
            _ => return Err(Usage),
        };
        match mode.replace(chosen) {
            Some(other) if other != chosen => Err(Usage),
            _ => Ok(()),
        }
    })?;
    let mode = mode.ok_or(Usage)?;
    // members cannot be picked out of an archive
    if names.is_empty() == (mode == TarMode::Create) {
        return Err(Usage);
    }
    Ok(Tar { mode, file, dir, gzip, verbose, names })
}

/// `name` is the command: gzip, gunzip or zcat.
pub fn gzip(name: &str, args: &[String]) -> Result<Gzip, Usage> {
    let mut out = Gzip { decompress: name != "gzip", to_stdout: name == "zcat", ..Gzip::default() };
    out.files = split(args, "", |flag, _| {
        match flag {
            'd' => out.decompress = true,
            'c' => out.to_stdout = true,
            'f' => out.force = true,
            'k' => out.keep = true,
            _ => return Err(Usage),
        }
        Ok(())
    })?;
    Ok(out)
}

pub fn zip(args: &[String]) -> Result<Zip, Usage> {
    let mut recurse = false;
    let mut operands = split(args, "", |flag, _| match flag {
        'r' => {
            recurse = true;
            Ok(())
        }
        'q' => Ok(()), // zip is always quiet here
        _ => Err(Usage),
    })?;
    if operands.len() < 2 || operands[0] == "-" {
        return Err(Usage);
    }
    let archive = operands.remove(0);
    Ok(Zip { recurse, archive, files: operands })
}

pub fn unzip(args: &[String]) -> Result<Unzip, Usage> {
    let (mut list, mut overwrite, mut dir) = (false, false, None);
    let mut operands = split(args, "d", |flag, value| {
        match flag {
            'l' => list = true,
            'o' => overwrite = true,
            'd' => dir = value,
            'q' => {}
            _ => return Err(Usage),
        }
        Ok(())
    })?;
    match (operands.pop(), operands.is_empty()) {
        (Some(archive), true) if archive != "-" => Ok(Unzip { list, overwrite, dir, archive }),
        _ => Err(Usage),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn words(line: &str) -> Vec<String> {
        line.split_whitespace().map(String::from).collect()
    }

    #[test]
    fn tar_lines() {
        for line in ["-czf a.tgz dir", "czf a.tgz dir", "-c -z -f a.tgz dir", "-czfa.tgz dir"] {
            let t = tar(&words(line)).unwrap();
            assert_eq!((t.mode, t.gzip, t.file.as_deref()), (TarMode::Create, true, Some("a.tgz")), "{line}");
            assert_eq!(t.names, ["dir"]);
        }
        let t = tar(&words("-xvf - -C /tmp/o")).unwrap();
        assert_eq!((t.mode, t.file, t.dir.as_deref(), t.verbose), (TarMode::Extract, None, Some("/tmp/o"), true));
        assert_eq!(tar(&words("-t")).unwrap().file, None);
        for line in ["", "-f a.tar", "-cf a.tar", "-cxf a.tar b", "-xf a.tar member", "-xf", "-q -t", "--list"] {
            assert_eq!(tar(&words(line)), Err(Usage), "{line}");
        }
    }

    #[test]
    fn gzip_lines() {
        let g = gzip("gzip", &words("-kf a b")).unwrap();
        assert_eq!((g.decompress, g.to_stdout, g.force, g.keep, g.files), (false, false, true, true, words("a b")));
        assert!(gzip("gunzip", &[]).unwrap().decompress);
        assert_eq!(gzip("zcat", &words("a.gz")).map(|g| (g.decompress, g.to_stdout)), Ok((true, true)));
        assert_eq!(gzip("gzip", &words("-9 a")), Err(Usage));
    }

    #[test]
    fn zip_lines() {
        let z = zip(&words("-qr a.zip x y")).unwrap();
        assert_eq!((z.recurse, z.archive.as_str(), z.files), (true, "a.zip", vec!["x".into(), "y".into()]));
        for line in ["a.zip", "-r", "- x", "-u a.zip x"] {
            assert_eq!(zip(&words(line)), Err(Usage), "{line}");
        }
        let u = unzip(&words("-o a.zip -d out")).unwrap();
        assert_eq!((u.overwrite, u.list, u.dir.as_deref(), u.archive.as_str()), (true, false, Some("out"), "a.zip"));
        for line in ["", "-l", "a.zip member", "-d out", "-"] {
            assert_eq!(unzip(&words(line)), Err(Usage), "{line}");
        }
    }
}
