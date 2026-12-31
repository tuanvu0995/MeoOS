//! What the sharing server writes: the web page of a folder (dark and light follow the visitor's device) and
//! the WebDAV answers. Every name is escaped. Tested on the host by `tools/test_share.rs`.

use alloc::format;
use alloc::string::String;

use super::http;

pub struct Item<'a> {
    pub name: &'a str,
    pub dir: bool,
    pub size: u64,
    /// Seconds since 1970.
    pub time: i64,
}

pub fn escape(s: &str) -> String {
    let mut out = String::new();
    for c in s.chars() {
        match c {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' => out.push_str("&quot;"),
            '\'' => out.push_str("&#39;"),
            c if (c as u32) < 32 && c != '\t' && c != '\n' => out.push('?'),
            c => out.push(c),
        }
    }
    out
}

pub fn size_text(n: u64) -> String {
    const UNITS: [&str; 4] = ["K", "M", "G", "T"];
    if n < 1024 {
        return format!("{}B", n);
    }
    let (mut unit, mut tenths) = (0, n * 10 / 1024);
    while tenths >= 10240 && unit < 3 {
        tenths /= 1024;
        unit += 1;
    }
    if tenths < 100 {
        format!("{}.{}{}", tenths / 10, tenths % 10, UNITS[unit])
    } else {
        format!("{}{}", tenths / 10, UNITS[unit])
    }
}

const STYLE: &str = "<style>\
:root{--bg:#f2efe6;--bar:#ebe7db;--fg:#3b4252;--dim:#505a6b;--line:#c2bba8;--pink:#c98fb0;--on:#2e3440}\
@media(prefers-color-scheme:dark){:root{--bg:#2b303b;--bar:#343b48;--fg:#c0c5ce;--dim:#a7adba;--line:#4c566a;--on:#2b303b}}\
body{margin:0;background:var(--bg);color:var(--fg);font:14px ui-monospace,Menlo,Consolas,monospace}\
header{display:flex;align-items:center;justify-content:space-between;height:40px;padding:0 12px;background:var(--bar);border-bottom:1px solid var(--line)}\
header b,li span.n{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}\
ul{list-style:none;margin:0;padding:0}li{border-bottom:1px solid var(--line)}\
a{display:flex;align-items:center;gap:8px;height:40px;padding:0 12px;color:inherit;text-decoration:none}\
i{flex:none;width:16px;height:16px;background:#81a1c1}i.d{background:#ebcb8b}\
i::before{content:'';display:block;width:10px;height:10px;margin:3px;background:var(--on);\
-webkit-mask:url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12' fill='none' stroke='black' stroke-width='1.4'><path d='M2.5 1.5h5l2 2v7h-7zM4.5 5.5h3M4.5 7.5h3'/></svg>\");\
mask:url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12' fill='none' stroke='black' stroke-width='1.4'><path d='M2.5 1.5h5l2 2v7h-7zM4.5 5.5h3M4.5 7.5h3'/></svg>\")}\
i.d::before{-webkit-mask-image:url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12' fill='none' stroke='black' stroke-width='1.4'><path d='M1.5 3h3l1 1.5h5v5.5h-9z'/></svg>\");\
mask-image:url(\"data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 12 12' fill='none' stroke='black' stroke-width='1.4'><path d='M1.5 3h3l1 1.5h5v5.5h-9z'/></svg>\")}\
span.n{flex:1}span.s,em{color:var(--dim);font-size:12px;font-style:normal}\
button{border:0;border-radius:4px;height:20px;padding:0 12px;background:var(--pink);color:var(--on);font:inherit;font-size:12px}\
</style>";

/* The browser already holds the Digest sign-in of this page: each chosen file is one PUT beside it */
const UPLOAD: &str = "<button onclick=\"f.click()\">Upload</button><input id=f type=file multiple hidden><script>\
f.onchange=async()=>{let b=location.pathname.replace(/\\/?$/,'/'),bad=[];for(let x of f.files){\
try{let r=await fetch(b+encodeURIComponent(x.name),{method:'PUT',body:x});if(!r.ok)bad.push(x.name)}\
catch(e){bad.push(x.name)}}if(bad.length)alert('Not uploaded: '+bad.join(', '));location.reload()}</script>";

/// The page of one folder. `path` is the folder's address ("/Name/sub"), `items` come folders first.
pub fn listing<'a>(title: &str, path: &str, write: bool, items: impl Iterator<Item = Item<'a>>) -> String {
    let mut s = format!(
        "<!doctype html><meta charset=utf-8><meta name=viewport content=\"width=device-width,initial-scale=1\">\
         <title>{0}</title>{1}<header><b>{0}</b>{2}</header><ul>",
        escape(title),
        STYLE,
        if write { UPLOAD } else { "<em>Read only</em>" }
    );
    for item in items {
        let mut href = http::encode(&format!("{}/{}", path.trim_end_matches('/'), item.name));
        if item.dir {
            href.push('/');
        }
        s.push_str(&format!(
            "<li><a href=\"{}\"><i{}></i><span class=n>{}</span><span class=s>{}</span></a></li>",
            href,
            if item.dir { " class=d" } else { "" },
            escape(item.name),
            if item.dir { String::new() } else { size_text(item.size) }
        ));
    }
    s.push_str("</ul>");
    s
}

pub const MULTI_START: &str = "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
pub const MULTI_END: &str = "</D:multistatus>";

const LOCKS: &str = "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope>\
<D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>";

/// One `<response>` of a PROPFIND. `path` is the entry's address, not encoded.
pub fn prop(path: &str, item: &Item) -> String {
    let mut href = http::encode(path);
    if item.dir && !href.ends_with('/') {
        href.push('/');
    }
    let kind = if item.dir {
        String::from("<D:resourcetype><D:collection/></D:resourcetype>")
    } else {
        format!(
            "<D:resourcetype/><D:getcontentlength>{}</D:getcontentlength><D:getetag>\"{:x}-{:x}\"</D:getetag>",
            item.size, item.time, item.size
        )
    };
    format!(
        "<D:response><D:href>{}</D:href><D:propstat><D:prop><D:displayname>{}</D:displayname>{}\
         <D:getlastmodified>{}</D:getlastmodified>{}</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>\
         </D:response>",
        href,
        escape(item.name),
        kind,
        http::date(item.time),
        LOCKS
    )
}

/// The answer to PROPPATCH: the system keeps none of the properties clients set, and says it did, as a refusal
/// makes Explorer give a copy up.
pub fn prop_set(path: &str) -> String {
    format!(
        "{}<D:response><D:href>{}</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat>\
         </D:response>{}",
        MULTI_START,
        http::encode(path),
        MULTI_END
    )
}

/// The answer to LOCK. Locks are not enforced: Finder writes only to a server that grants them.
pub fn lock(path: &str, token: &str) -> String {
    format!(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>\
         <D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>infinity</D:depth>\
         <D:timeout>Second-3600</D:timeout><D:locktoken><D:href>{}</D:href></D:locktoken>\
         <D:lockroot><D:href>{}</D:href></D:lockroot></D:activelock></D:lockdiscovery></D:prop>",
        token,
        http::encode(path)
    )
}
