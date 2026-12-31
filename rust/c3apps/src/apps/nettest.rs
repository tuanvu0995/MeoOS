//! nettest: a console check of the network API for Rust apps (meokit::net), and its smallest example.
//!   nettest <host> [port]     resolve, connect, send an HTTP HEAD request, print the status line
//!   nettest udp <host> <port> <text>   send one datagram and print the reply (an echo server answers)
use meokit::net::{self, TcpStream, UdpSocket};
use meokit::println;
use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

pub fn main(args: Vec<String>) -> i32 {
    let mut rnd = [0u8; 8];
    if !net::random(&mut rnd) {
        println!("nettest: the random number generator is not seeded");
        return 1;
    }
    println!("random: {}", rnd.iter().map(|b| format!("{:02x}", b)).collect::<String>());

    if args.len() == 5 && args[1] == "udp" {
        let Some(ip) = net::resolve(&args[2]) else {
            println!("nettest: cannot resolve {}", args[2]);
            return 1;
        };
        let port = args[3].parse().unwrap_or(7);
        let run = || -> Result<String, net::NetError> {
            let s = UdpSocket::bind(0)?;
            s.set_timeout(3000);
            s.send_to(args[4].as_bytes(), ip, port)?;
            let mut buf = [0u8; 256];
            let (n, from, from_port) = s.recv_from(&mut buf)?;
            Ok(format!("{} bytes from {}:{}: {}", n, net::ip_text(from), from_port, String::from_utf8_lossy(&buf[..n])))
        };
        return match run() {
            Ok(line) => {
                println!("udp: {}", line);
                0
            }
            Err(e) => {
                println!("nettest: udp: {:?}", e);
                1
            }
        };
    }

    let Some(host) = args.get(1) else {
        println!("usage: nettest <host> [port] | nettest udp <host> <port> <text>");
        return 2;
    };
    let port = args.get(2).and_then(|p| p.parse().ok()).unwrap_or(80);
    match net::resolve(host) {
        Some(ip) => println!("resolve: {} is {}", host, net::ip_text(ip)),
        None => {
            println!("nettest: cannot resolve {}", host);
            return 1;
        }
    }
    let run = || -> Result<String, net::NetError> {
        let s = TcpStream::connect(host, port)?;
        s.set_timeout(5000);
        s.write_all(format!("HEAD / HTTP/1.0\r\nHost: {}\r\n\r\n", host).as_bytes())?;
        let mut reply = Vec::new();
        let mut buf = [0u8; 512];
        loop {
            let n = s.read(&mut buf)?;
            if n == 0 {
                break;
            }
            reply.extend_from_slice(&buf[..n]);
        }
        let text = String::from_utf8_lossy(&reply);
        Ok(format!("{} bytes, first line: {}", reply.len(), text.lines().next().unwrap_or("")))
    };
    match run() {
        Ok(line) => {
            println!("tcp: {}", line);
            0
        }
        Err(e) => {
            println!("nettest: tcp: {:?}", e);
            1
        }
    }
}
