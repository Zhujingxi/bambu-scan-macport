use std::{fs, io::Write, path::Path};

use sha2::{Digest, Sha256};
use tempfile::NamedTempFile;

use crate::CompiledModule;

fn checksum(path: &Path, metadata: &[u8], source: &[u8]) -> [u8; 32] {
    let mut hash = Sha256::new();
    hash.update(env!("PTX2MSL_FINGERPRINT").as_bytes());
    hash.update(path.file_name().unwrap_or_default().as_encoded_bytes());
    hash.update((metadata.len() as u64).to_le_bytes());
    hash.update(metadata);
    hash.update(source);
    hash.finalize().into()
}

pub(crate) fn load(path: &Path) -> Option<CompiledModule> {
    let record = fs::read(path.with_extension("ptxmeta-v1")).ok()?;
    let (digest, metadata) = record.split_at_checked(32)?;
    let source = fs::read_to_string(path).ok()?;
    if digest != checksum(path, metadata, source.as_bytes()) {
        return None;
    }
    let mut module: CompiledModule = serde_json::from_slice(metadata).ok()?;
    module.msl_source = source;
    Some(module)
}

fn replace(path: &Path, data: &[u8]) -> std::io::Result<()> {
    let mut file = NamedTempFile::new_in(path.parent().unwrap_or(Path::new(".")))?;
    file.write_all(data)?;
    file.persist(path)?;
    Ok(())
}

pub(crate) fn store(path: &Path, module: &CompiledModule) -> std::io::Result<()> {
    let mut record = vec![0; 32];
    serde_json::to_writer(&mut record, module)?;
    let digest = checksum(path, &record[32..], module.msl_source.as_bytes());
    record[..32].copy_from_slice(&digest);
    replace(path, module.msl_source.as_bytes())?;
    replace(&path.with_extension("ptxmeta-v1"), &record)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cached_shader_requires_matching_source_metadata_and_key() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("test.msl");
        let metadata = path.with_extension("ptxmeta-v1");
        let compiled = crate::compile_ptx_to_msl(
            ".version 8.4\n.target sm_86\n.address_size 64\n\
             .visible .global .u32 value = 42;\n\
             .visible .entry copy(.param .u64 out) { ret; }",
        )
        .unwrap();
        store(&path, &compiled).unwrap();
        let cached = load(&path).unwrap();
        assert_eq!(cached.msl_source, compiled.msl_source);
        assert_eq!(
            serde_json::to_vec(&cached).unwrap(),
            serde_json::to_vec(&compiled).unwrap()
        );
        let other = dir.path().join("other.msl");
        fs::copy(&path, &other).unwrap();
        fs::copy(&metadata, other.with_extension("ptxmeta-v1")).unwrap();
        assert!(load(&other).is_none());
        fs::write(&path, "truncated").unwrap();
        assert!(load(&path).is_none());
        store(&path, &compiled).unwrap();
        fs::write(&metadata, b"partial").unwrap();
        assert!(load(&path).is_none());
    }
}
