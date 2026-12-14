//! nxextract: ExeFS and RomFS of any Switch title from your own NSP/XCI dump. No keys ship with this tool: every key is
//! read from the player's own prod.keys. Container, NCA, key and NSO code from Witch-Time (GPL-3.0), unchanged.
#![allow(dead_code)]
mod container;
mod crypto;
mod keys;
mod nca;
mod nso;
mod storage;
mod util;

use std::collections::HashMap;
use std::path::{Path, PathBuf};

fn die(e: impl std::fmt::Display) -> ! {
    eprintln!("nxextract: {}", e);
    std::process::exit(1)
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let opt = |k: &str| args.iter().position(|a| a == k).and_then(|i| args.get(i + 1)).map(PathBuf::from);
    if args.first().map(String::as_str) == Some("nso2elf") && args.len() == 3 {
        let d = std::fs::read(&args[1]).unwrap_or_else(|e| die(e));
        let c = nso::nso2elf(&d).unwrap_or_else(|e| die(e));
        for l in &c.report {
            println!("{}", l);
        }
        if !c.hashes_ok {
            die("segment hash mismatch")
        }
        std::fs::write(&args[2], &c.elf).unwrap_or_else(|e| die(e));
        return;
    }
    if args.len() < 2 || !["list", "extract"].contains(&args[0].as_str()) {
        die("usage: nxextract list|extract <dump.xci|nsp> [<update.nsp>] --keys <prod.keys> [--title-keys <title.keys>] [--out <dir>] [--no-romfs | --romfs-image]\n       nxextract nso2elf <in.nso> <out.elf>");
    }
    let mut files: Vec<PathBuf> = Vec::new();
    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--keys" | "--title-keys" | "--out" => i += 1,
            a if a.starts_with("--") => {}
            a => files.push(PathBuf::from(a)),
        }
        i += 1;
    }
    let kp = opt("--keys").unwrap_or_else(|| die("--keys <prod.keys> is needed"));
    let keys = keys::KeySet::load_prod_keys(&kp, opt("--title-keys").as_deref()).unwrap_or_else(|e| die(e));
    let mut entries = Vec::new();
    for f in &files {
        entries.extend(container::open_package(f).unwrap_or_else(|e| die(e)));
    }
    let mut tickets: HashMap<[u8; 16], ([u8; 16], bool)> = HashMap::new();
    for e in &entries {
        if e.name.to_ascii_lowercase().ends_with(".tik") {
            if let Ok(t) = e.slice.read_vec_at(0, e.slice.len as usize).and_then(|b| keys::parse_ticket(&b)) {
                tickets.insert(t.rights_id, (t.encrypted_title_key, t.is_personalized));
            }
        }
    }
    let kinds = ["Program", "Meta", "Control", "Manual", "Data", "PublicData"];
    let mut programs = Vec::new();
    let mut controls = Vec::new();
    for e in entries {
        if !e.name.to_ascii_lowercase().ends_with(".nca") {
            println!("{:<44} {:>12}", e.name, e.slice.len);
            continue;
        }
        let (name, len) = (e.name.clone(), e.slice.len);
        match nca::Nca::open(e.name, e.slice, &keys, &tickets) {
            Ok(n) => {
                println!(
                    "{:<44} {:>12} {:<8} title {:016X} idx {} sdk {}.{}.{}.{} bktr {} key {}",
                    name,
                    len,
                    kinds.get(n.content_type as usize).unwrap_or(&"?"),
                    n.title_id,
                    n.content_index,
                    n.sdk_version >> 24,
                    n.sdk_version >> 16 & 255,
                    n.sdk_version >> 8 & 255,
                    n.sdk_version & 255,
                    n.has_bktr_patch(),
                    n.key_error.as_deref().unwrap_or("ok")
                );
                if n.is_program() {
                    programs.push(n)
                } else if n.content_type == 2 {
                    controls.push(n)
                }
            }
            Err(x) => println!("{:<44} {:>12} {}", name, len, x),
        }
    }
    // the update (title ...800 or a BKTR patch) over the base
    let upd = programs.iter().position(|n| n.has_bktr_patch() || n.title_id & 0x800 != 0);
    let base = programs.iter().position(|n| !n.has_bktr_patch() && n.title_id & 0x800 == 0);
    let Some(top) = upd.or(base).map(|i| &programs[i]) else { die("no Program NCA") };
    let ex = top.open_exefs().unwrap_or_else(|e| die(e));
    for e in &ex.entries {
        let d = ex.read_file(&e.name).ok().flatten().unwrap_or_default();
        let id = if d.len() > 0x60 && &d[..4] == b"NSO0" { util::hex(&d[0x40..0x54]) } else { String::new() };
        println!("exefs/{:<12} {:>10} {}", e.name, e.size, id);
    }
    let rom = top.open_romfs(base.map(|i| &programs[i]));
    match &rom {
        Ok(r) => println!("romfs: {} files, {} bytes", r.files.len(), r.files.iter().map(|f| f.size).sum::<u64>()),
        Err(e) => println!("romfs: {}", e),
    }
    if args[0] == "extract" {
        let out = opt("--out").unwrap_or_else(|| die("--out <dir> is needed"));
        ex.extract_all(&out.join("exefs")).unwrap_or_else(|e| die(e));
        // control.nacp and the icons, of the update when there is one
        if let Some(c) = controls.iter().max_by_key(|n| n.sdk_version) {
            match c.open_romfs(None).and_then(|r| r.extract_all(&out.join("control"), &mut |_, _, _, _| {})) {
                Ok(n) => println!("control: {} files", n.0),
                Err(e) => println!("control: {}", e),
            }
        }
        if !args.iter().any(|a| a == "--no-romfs") {
            let r = rom.unwrap_or_else(|e| die(e));
            if args.iter().any(|a| a == "--romfs-image") {
                let sha = r.write_image(&out.join("romfs")).unwrap_or_else(|e| die(e));
                println!("romfs.bin sha256 {}", sha);
                return;
            }
            let n = r.extract_all(Path::new(&out.join("romfs")), &mut |_, _, _, _| {}).unwrap_or_else(|e| die(e));
            println!("romfs: {} files ({} written)", n.0, n.1);
        }
    }
}
