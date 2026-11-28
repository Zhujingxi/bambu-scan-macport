use std::{collections::hash_map::DefaultHasher, fs, hash::Hasher};

fn main() {
    let mut fingerprint = DefaultHasher::new();
    let mut files: Vec<_> = fs::read_dir("src")
        .unwrap()
        .map(|entry| entry.unwrap().path())
        .filter(|path| path.extension() == Some("rs".as_ref()))
        .collect();
    files.sort();
    for path in files {
        fingerprint.write(&fs::read(path).unwrap());
    }
    println!("cargo:rerun-if-changed=src");
    println!(
        "cargo:rustc-env=PTX2MSL_FINGERPRINT={:016x}",
        fingerprint.finish()
    );
}
