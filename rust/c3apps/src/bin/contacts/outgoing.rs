//! What Contacts hands to another app. Pure; the hand-off call itself is in `dialogs.rs`.

use alloc::string::String;
use alloc::vec::Vec;

/// The type of "Write email" and the app that takes it (agreed with Mail).
pub const MAIL_MIME: &str = "message/rfc822";
pub const MAIL_APP: &str = "meo-mail";

/// The address when it is one plain address: exactly one `@` with something on both sides, and none of the
/// characters that would end it or add another recipient or header (`, ; < > " ( ) [ ] : \`, spaces, controls).
pub fn mail_address(address: &str) -> Option<&str> {
    let address = address.trim();
    let bad = |c: char| c.is_control() || c.is_whitespace() || ",;<>\"()[]:\\".contains(c);
    let (local, domain) = address.split_once('@')?;
    (!local.is_empty() && !domain.is_empty() && !domain.contains('@') && !address.contains(bad)).then_some(address)
}

/// The headers of a new message to `address`, written as "Name <address>" when the contact has a name; then an
/// empty line and no body. Nothing is sent by this. None when `address` is not one plain address.
pub fn mail_to(name: &str, address: &str) -> Option<Vec<u8>> {
    let address = mail_address(address)?;
    let name: String = name.chars().filter(|c| !c.is_control()).collect();
    let name = name.trim();
    let mut out = String::from("To: ");
    if !name.is_empty() {
        // a display name with specials is a quoted string
        if name.chars().any(|c| !(c.is_alphanumeric() || c == ' ' || c == '-' || c == '\'')) {
            out.push('"');
            for c in name.chars() {
                if c == '"' || c == '\\' {
                    out.push('\\');
                }
                out.push(c);
            }
            out.push('"');
        } else {
            out.push_str(name);
        }
        out.push_str(" <");
        out.push_str(&address);
        out.push('>');
    } else {
        out.push_str(&address);
    }
    out.push_str("\r\n\r\n");
    Some(out.into_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn text(name: &str, address: &str) -> String {
        String::from_utf8(mail_to(name, address).unwrap()).unwrap()
    }

    #[test]
    fn a_name_and_an_address() {
        assert_eq!(text("Ada Byron", "ada@example.org"), "To: Ada Byron <ada@example.org>\r\n\r\n");
        assert_eq!(text("", "ada@example.org"), "To: ada@example.org\r\n\r\n");
    }

    #[test]
    fn specials_are_quoted_and_breaks_cannot_start_a_header() {
        assert_eq!(text("Byron, Ada", "a@example.org"), "To: \"Byron, Ada\" <a@example.org>\r\n\r\n");
        assert_eq!(text("A \"B\"", "a@example.org"), "To: \"A \\\"B\\\"\" <a@example.org>\r\n\r\n");
        let t = text("Ada\r\nBcc: x@example.org", "a@example.org");
        assert_eq!(t.matches("\r\n").count(), 2);
        assert!(!t.contains("\r\nBcc"));
    }

    #[test]
    fn only_one_plain_address_is_taken() {
        for bad in [
            "", "a", "@x.org", "a@", "a@@x.org", "a@b@x.org", "a@x.org,evil@y.org", "a@x.org;evil@y.org",
            "a@x.org evil@y.org", "a@x.org\\,evil@y.org", "\"a\"@x.org", "<a@x.org>", "Ada <a@x.org>", "a(c)@x.org",
            "a@[1.2.3.4]", "a:b@x.org", "a@x.org\r\nBcc: y@example.org", "a\\b@x.org",
        ] {
            assert!(mail_to("Ada", bad).is_none(), "{bad:?}");
        }
        assert_eq!(mail_address(" a.b+c@x.org "), Some("a.b+c@x.org"));
    }
}
