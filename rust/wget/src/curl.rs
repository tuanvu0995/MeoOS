//! curl: the part of curl that scripts use, over the same client as wget (docs/network/https.md).

use crate::{file_name, report, write_all, STDOUT};
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use c3https::{Client, Error, Request};
use meokit::fs::{self, Replacement};

const USAGE: &str = "usage: curl [-sSfiIL] [-o file | -O] [-X method] [-H 'name: value']... [-d data]... url";

/// The largest request body.
const MAX_DATA: usize = 8 * 1024 * 1024;

/// What curl's users expect from a status (curl(1), "Exit codes").
const UNKNOWN_OPTION: i32 = 2;
const HTTP_STATUS: i32 = 22;
const WRITE_FAILED: i32 = 23;

#[derive(Default)]
struct Options {
    url: String,
    output: Option<String>,
    remote_name: bool,
    follow: bool,
    method: Option<String>,
    headers: Vec<(String, String)>,
    data: Option<Vec<u8>>,
    head: bool,
    include: bool,
    silent: bool,
    show_errors: bool,
    fail: bool,
}

/// An exit status with what to say about it.
struct Failure(i32, String);

fn usage(message: String) -> Failure {
    Failure(UNKNOWN_OPTION, message)
}

fn status_of(e: &Error) -> i32 {
    match e {
        Error::BadUrl => 3,
        Error::UnsupportedScheme => 1,
        Error::Dns => 6,
        Error::Denied | Error::Connect | Error::ConnectTimeout => 7,
        Error::Http(_) => 8,
        Error::Timeout => 28,
        Error::Tls(_) | Error::NoEntropy => 35,
        Error::TooManyRedirects | Error::InsecureRedirect => 47,
        Error::Certificate(_) | Error::ClockNotSet => 60,
        Error::NoRoots => 77,
        Error::File(_) | Error::Aborted => WRITE_FAILED,
        _ => 56,
    }
}

impl From<Error> for Failure {
    fn from(e: Error) -> Failure {
        Failure(status_of(&e), e.to_string())
    }
}

/// `-d` as curl takes it: `@file` is the contents of the file without its line ends.
fn data_argument(value: &str, raw: bool) -> Result<Vec<u8>, Failure> {
    match value.strip_prefix('@') {
        Some(path) if !raw => {
            let mut data = fs::read_limited(path, MAX_DATA)
                .map_err(|e| Failure(26, format!("{path}: {}", e.message())))?;
            data.retain(|&b| b != b'\r' && b != b'\n');
            Ok(data)
        }
        _ => Ok(value.as_bytes().to_vec()),
    }
}

fn parse(args: &[String]) -> Result<Options, Failure> {
    let mut options = Options::default();
    let mut urls: Vec<&String> = Vec::new();
    let mut at = 0;
    while at < args.len() {
        let argument = &args[at];
        at += 1;
        // the short letters of this argument, or the one a long name stands for
        let letters: String = if let Some(long) = argument.strip_prefix("--") {
            let short = match long {
                "silent" => "s",
                "show-error" => "S",
                "fail" => "f",
                "include" => "i",
                "head" => "I",
                "location" => "L",
                "output" => "o",
                "remote-name" => "O",
                "request" => "X",
                "header" => "H",
                "data" => "d",
                "data-raw" => "d",
                "url" => {
                    urls.push(args.get(at).ok_or_else(|| usage(String::from("--url needs a value")))?);
                    at += 1;
                    continue;
                }
                "insecure" => "k",
                _ => return Err(usage(format!("unknown option --{long}"))),
            };
            short.into()
        } else if argument.len() > 1 && argument.starts_with('-') {
            argument[1..].into()
        } else {
            urls.push(argument);
            continue;
        };
        let raw = argument == "--data-raw";
        let mut letters = letters.chars();
        while let Some(letter) = letters.next() {
            match letter {
                's' => options.silent = true,
                'S' => options.show_errors = true,
                'f' => options.fail = true,
                'i' => options.include = true,
                'I' => options.head = true,
                'L' => options.follow = true,
                'O' => options.remote_name = true,
                'o' | 'X' | 'H' | 'd' => {
                    // the value is the rest of the argument, or the next one
                    let mut value: String = letters.by_ref().collect();
                    if value.is_empty() {
                        value = args.get(at).ok_or_else(|| usage(format!("-{letter} needs a value")))?.clone();
                        at += 1;
                    }
                    match letter {
                        'o' => options.output = Some(value),
                        'X' => options.method = Some(value),
                        'H' => {
                            let (name, content) =
                                value.split_once(':').ok_or_else(|| usage(format!("not a header: {value}")))?;
                            options.headers.push((name.trim().into(), content.trim().into()));
                        }
                        _ => {
                            let data = data_argument(&value, raw)?;
                            let all = options.data.get_or_insert_with(Vec::new);
                            if !all.is_empty() {
                                all.push(b'&');
                            }
                            all.extend_from_slice(&data);
                            if all.len() > MAX_DATA {
                                return Err(usage(String::from("the data is too large")));
                            }
                        }
                    }
                }
                'k' => return Err(usage(String::from("-k is not supported: certificates are always checked"))),
                _ => return Err(usage(format!("unknown option -{letter}"))),
            }
        }
    }
    match urls[..] {
        [url] => options.url = if url.contains("://") { url.clone() } else { format!("http://{url}") },
        _ => return Err(usage(String::from(USAGE))),
    }
    Ok(options)
}

/// Where the response goes.
enum Sink {
    Output,
    File(Replacement),
}

impl Sink {
    fn write(&mut self, data: &[u8]) -> Result<(), Failure> {
        match self {
            Sink::Output => write_all(STDOUT, data).map_err(|_| Failure(WRITE_FAILED, String::from("cannot write the output"))),
            Sink::File(file) => file.write(data).map_err(|e| Failure(WRITE_FAILED, e.message())),
        }
    }
}

fn transfer(options: &Options) -> Result<(), Failure> {
    let output = match &options.output {
        Some(name) if name == "-" => None,
        Some(name) => Some(name.clone()),
        None if options.remote_name => Some(file_name(&options.url)?),
        None => None,
    };
    let method = match &options.method {
        Some(m) => m.as_str(),
        None if options.head => "HEAD",
        None if options.data.is_some() => "POST",
        None => "GET",
    };
    let mut request = Request::new(method, &options.url);
    for (name, value) in options.headers.iter().filter(|(_, value)| !value.is_empty()) {
        request = request.header(name, value);
    }
    if let Some(data) = &options.data {
        if !options.headers.iter().any(|(n, _)| n.eq_ignore_ascii_case("content-type")) {
            request = request.header("Content-Type", "application/x-www-form-urlencoded");
        }
        request = request.body(data);
    }
    let mut client = Client::new();
    if !options.follow {
        client.max_redirects = 0;
    }
    let mut response = client.send(&request)?;
    if options.fail && response.status >= 400 {
        return Err(Failure(HTTP_STATUS, format!("the server returned status {}", response.status)));
    }
    let cannot = |name: &str, e: fs::Error| Failure(WRITE_FAILED, format!("{name}: {}", e.message()));
    // a file is replaced only when all of the response has arrived
    let mut sink = match &output {
        Some(name) => Sink::File(Replacement::new(name).map_err(|e| cannot(name, e))?),
        None => Sink::Output,
    };
    if options.head || options.include {
        let mut head = format!("{} {} {}\r\n", response.version, response.status, response.reason);
        for (name, value) in &response.headers {
            head += &format!("{name}: {value}\r\n");
        }
        head += "\r\n";
        sink.write(head.as_bytes())?;
    }
    if !options.head {
        let mut buffer = [0u8; 4096];
        loop {
            let n = response.read(&mut buffer)?;
            if n == 0 {
                break;
            }
            sink.write(&buffer[..n])?;
        }
    }
    if let Sink::File(file) = sink {
        let name = output.as_deref().unwrap_or("");
        file.commit().map_err(|e| cannot(name, e))?;
    }
    Ok(())
}

/// `args` without the name of the program; the exit status.
pub fn run(args: &[String]) -> i32 {
    // -s hides messages also when the options that follow are wrong
    let quiet = |letter: char| args.iter().any(|a| a.starts_with('-') && !a.starts_with("--") && a.contains(letter));
    let result = parse(args).and_then(|options| transfer(&options));
    let Err(Failure(status, message)) = result else { return 0 };
    if !quiet('s') || quiet('S') {
        report(&format!("curl: {message}"));
    }
    status
}
