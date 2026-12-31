//! The contacts on disk: one vCard file a person in `~/.appdata/contacts/`. A file's name is made here and never
//! from what is in a card.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use meokit::{fs, random, sandbox, sys};
use vcard::{Card, FolderReader, MAX_CARD_BYTES};

const EXTENSION: &str = ".vcf";

pub struct Contact {
    /// The file's name in the folder; stands for the contact while the app runs.
    pub file: String,
    pub card: Card,
    pub name: String,
    pub key: String,
}

impl Contact {
    fn new(file: String, card: Card) -> Contact {
        let name = card.display_name();
        let key = vcard::sort_key(&name);
        Contact { file, card, name, key }
    }
}

pub struct Store {
    folder: String,
    /// In the order of the list.
    pub contacts: Vec<Contact>,
    /// Files that could not be read; they are left as they are.
    pub unreadable: usize,
}

impl Store {
    pub fn load() -> Store {
        let folder = format!("{}/{}", sandbox::home_dir().trim_end_matches('/'), vcard::FOLDER);
        let mut store = Store { folder, contacts: Vec::new(), unreadable: 0 };
        let mut entries = match fs::read_dir(&store.folder) {
            Ok(entries) => entries,
            Err(e) => {
                store.unreadable = usize::from(e != fs::Error::NOT_FOUND);
                return store;
            }
        };
        // by name, as every reader of the folder takes them: at a limit they all keep the same contacts
        entries.sort_by(|a, b| a.name.cmp(&b.name));
        let mut reader = FolderReader::default();
        for entry in entries.iter().filter(|e| !e.is_dir && !e.is_link && vcard::is_contact_file(e.name.as_bytes())) {
            let data = fs::read_limited(&store.path(&entry.name), MAX_CARD_BYTES);
            match data.ok().and_then(|d| reader.card(&d)) {
                Some(card) => store.contacts.push(Contact::new(entry.name.clone(), card)),
                None => store.unreadable += 1,
            }
        }
        store.sort();
        store
    }

    fn path(&self, file: &str) -> String {
        format!("{}/{file}", self.folder)
    }

    fn sort(&mut self) {
        self.contacts.sort_by(|a, b| vcard::order(&a.key, &b.key).then_with(|| a.file.cmp(&b.file)));
    }

    pub fn find(&self, file: &str) -> Option<&Contact> {
        self.contacts.iter().find(|c| c.file == file)
    }

    fn make_folder(&self) {
        if let Some((parent, _)) = self.folder.rsplit_once('/') {
            let _ = fs::create_dir(parent); // fails when it exists, which is fine
        }
        let _ = fs::create_dir(&self.folder);
    }

    /// A file name nothing has.
    fn new_file(&self) -> String {
        let mut n = u64::from(sys::now_ms());
        loop {
            let id = random::bytes::<8>().map_or(n, u64::from_le_bytes);
            let file = format!("{id:016x}{EXTENSION}");
            if self.find(&file).is_none() && !fs::exists(&self.path(&file)) {
                return file;
            }
            n = n.wrapping_add(1);
        }
    }

    fn text(card: &Card) -> Result<String, String> {
        let text = vcard::write(card);
        if text.len() > MAX_CARD_BYTES {
            return Err(String::from("Not saved: too large"));
        }
        Ok(text)
    }

    /// Writes a contact, a new one without `file`, and returns its file name. On stable storage on return.
    pub fn save(&mut self, file: Option<&str>, card: Card) -> Result<String, String> {
        let text = Store::text(&card)?;
        self.make_folder();
        let file = file.map_or_else(|| self.new_file(), String::from);
        fs::save(&self.path(&file), text.as_bytes()).map_err(|e| format!("Not saved: {}", e.message()))?;
        self.contacts.retain(|c| c.file != file);
        self.contacts.push(Contact::new(file.clone(), card));
        self.sort();
        Ok(file)
    }

    /// New contacts of an import. Each file is written beside its name and renamed, without waiting for the
    /// disk as `save` does: a hundred waits would hold the window.
    pub fn add(&mut self, cards: &[Card]) -> Result<(), String> {
        self.make_folder();
        let mut failed = Ok(());
        for card in cards {
            let text = match Store::text(card) {
                Ok(text) => text,
                Err(e) => {
                    failed = Err(e);
                    continue;
                }
            };
            let file = self.new_file();
            let path = self.path(&file);
            let temp = format!("{path}.tmp");
            if let Err(e) = fs::write(&temp, text.as_bytes()).and_then(|()| fs::rename(&temp, &path)) {
                let _ = fs::remove(&temp);
                failed = Err(format!("Not saved: {}", e.message()));
                break;
            }
            self.contacts.push(Contact::new(file, card.clone()));
        }
        self.sort();
        failed
    }

    pub fn delete(&mut self, file: &str) -> Result<(), String> {
        if self.find(file).is_none() {
            return Ok(());
        }
        fs::remove(&self.path(file)).map_err(|e| format!("Not deleted: {}", e.message()))?;
        self.contacts.retain(|c| c.file != file);
        Ok(())
    }

    /// Writes the contact `file`, or all of them, into one file at `path`.
    pub fn export(&self, file: Option<&str>, path: &str) -> Result<(), String> {
        let text: String = self
            .contacts
            .iter()
            .filter(|c| file.is_none_or(|f| f == c.file))
            .map(|c| vcard::write(&c.card))
            .collect();
        fs::save(path, text.as_bytes()).map_err(|e| format!("Not exported: {}", e.message()))
    }
}
