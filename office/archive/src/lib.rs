// Derived from MultiTool Office archive extraction. See ../../NOTICE and licenses.
use flate2::read::MultiGzDecoder;
use sevenz_rust2::{ArchiveReader, Password};
use std::{
    fs::{self, File},
    io::{self, Read},
    path::{Path, PathBuf},
};
use zip::ZipArchive;

// UnRAR source code may be used in any software to handle
// RAR archives without limitations free of charge, but cannot be
// used to develop RAR (WinRAR) compatible archiver and to
// re-create RAR compression algorithm, which is proprietary.
// Distribution of modified UnRAR source code in separate form
// or as a part of other software is permitted, provided that
// full text of this paragraph, starting from "UnRAR source code"
// words, is included in license, or in documentation if license
// is not available, and in source code comments of resulting package.
use unrar_rs::RarArchive;



type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Format {
    Zip,
    SevenZip,
    Rar,
    Tar,
    TarGz,
    Gzip,
}

impl Format {
    fn from_path(path: &Path) -> Result<(Self, &str)> {
        let name = path
            .file_name()
            .and_then(|name| name.to_str())
            .ok_or("无效的压缩包名称。")?;
        let lower = name.to_ascii_lowercase();
        for (suffix, format) in [
            (".tar.gz", Self::TarGz),
            (".tgz", Self::TarGz),
            (".gz", Self::Gzip),
            (".tar", Self::Tar),
            (".zip", Self::Zip),
            (".7z", Self::SevenZip),
            (".rar", Self::Rar),
        ] {
            if lower.ends_with(suffix) && name.len() > suffix.len() {
                return Ok((format, &name[..name.len() - suffix.len()]));
            }
        }
        Err("支持 ZIP、7z、RAR、TAR、TAR.GZ 和 GZ 文件。".into())
    }
}

fn member_path(name: &str) -> Result<PathBuf> {
    if name.starts_with(['/', '\\']) {
        return Err("压缩包包含绝对路径。".into());
    }
    let mut path = PathBuf::new();
    for part in name.trim_end_matches(['/', '\\']).split(['/', '\\']) {
        if part == "." {
            continue;
        }
        let device = part
            .split('.')
            .next()
            .unwrap_or_default()
            .trim_end()
            .to_ascii_uppercase();
        let port = device
            .strip_prefix("COM")
            .or_else(|| device.strip_prefix("LPT"));
        if part.is_empty()
            || part == ".."
            || part.ends_with([' ', '.'])
            || part
                .chars()
                .any(|ch| ch.is_control() || "<>:\"|?*".contains(ch))
            || matches!(
                device.as_str(),
                "CON" | "NUL" | "PRN" | "AUX" | "CONIN$" | "CONOUT$"
            )
            || port.is_some_and(|suffix| {
                matches!(
                    suffix,
                    "0" | "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "¹" | "²" | "³"
                )
            })
        {
            return Err(format!("压缩包包含无效的 Windows 文件名：{name}").into());
        }
        path.push(part);
    }
    Ok(path)
}

fn member_dir(root: &Path, name: &str) -> Result<()> {
    fs::create_dir_all(root.join(member_path(name)?))?;
    Ok(())
}

fn member_file(root: &Path, name: &str) -> Result<File> {
    let relative = member_path(name)?;
    if relative.as_os_str().is_empty() {
        return Err("压缩包包含空文件名。".into());
    }
    let path = root.join(relative);
    fs::create_dir_all(path.parent().ok_or("无效的解压路径。")?)?;
    Ok(File::create_new(path)?)
}

fn unpack_zip(file: File, target: &Path, password: &str) -> Result<()> {
    let mut archive = ZipArchive::new(file)?;
    for index in 0..archive.len() {
        let encrypted = archive.by_index_raw(index)?.encrypted();
        if encrypted && password.is_empty() {
            return Err("压缩包需要密码。".into());
        }
        let mut entry = if encrypted {
            archive.by_index_decrypt(index, password.as_bytes())?
        } else {
            archive.by_index(index)?
        };
        if entry
            .unix_mode()
            .is_some_and(|mode| !matches!(mode & 0o170000, 0 | 0o100000 | 0o040000))
        {
            return Err("压缩包包含链接或特殊文件。".into());
        }
        if entry.is_dir() {
            member_dir(target, entry.name())?;
        } else {
            let mut output = member_file(target, entry.name())?;
            io::copy(&mut entry, &mut output)?;
        }
    }
    Ok(())
}

fn unpack_7z(file: File, target: &Path, password: &str) -> Result<()> {
    let mut archive =
        ArchiveReader::new_with_memory_limit(file, Password::new(password), 512 * 1024)?;
    archive.for_each_entries(|entry, reader| {
        let extracted = (|| -> Result<()> {
            let unix_kind = (entry.windows_attributes >> 16) & 0o170000;
            if entry.is_anti_item
                || (entry.has_windows_attributes
                    && (entry.windows_attributes & 0x400 != 0
                        || !matches!(unix_kind, 0 | 0o100000 | 0o040000)))
            {
                return Err("压缩包包含链接或特殊条目。".into());
            }
            if entry.is_directory() {
                member_dir(target, entry.name())
            } else {
                io::copy(reader, &mut member_file(target, entry.name())?)?;
                Ok(())
            }
        })();
        extracted
            .map(|_| true)
            .map_err(|error| sevenz_rust2::Error::Other(error.to_string().into()))
    })?;
    Ok(())
}

fn unpack_tar(reader: impl Read, target: &Path) -> Result<()> {
    let mut archive = tar::Archive::new(reader);
    for entry in archive.entries()? {
        let mut entry = entry?;
        let kind = entry.header().entry_type();
        let path = entry.path_bytes();
        let name = std::str::from_utf8(&path)?;
        if kind.is_dir() {
            member_dir(target, name)?;
        } else if kind.is_file() {
            let mut output = member_file(target, name)?;
            io::copy(&mut entry, &mut output)?;
        } else {
            return Err("压缩包包含链接或特殊文件。".into());
        }
    }
    Ok(())
}

fn unpack_rar(file: File, target: &Path, password: &str) -> Result<()> {
    let mut archive = if password.is_empty() {
        RarArchive::open(file)?
    } else {
        RarArchive::open_with_password(file, password)?
    };
    for index in 0..archive.len() {
        let info = archive.entry_info(index).ok_or("RAR 文件条目无效。")?;
        if info.is_symlink
            || info.is_hardlink
            || info.is_file_copy
            || archive.member_redirection(index)?.is_some()
        {
            return Err("压缩包包含链接或文件重定向。".into());
        }
        if info.is_directory {
            member_dir(target, &info.raw_name)?;
        } else {
            archive
                .by_index(index)?
                .copy_to(&mut member_file(target, &info.raw_name)?)?;
        }
    }
    Ok(())
}

#[cfg(windows)]
pub(crate) fn publish_without_overwrite(from: &Path, to: &Path) -> io::Result<()> {
    use std::os::windows::ffi::OsStrExt;
    use windows::{core::PCWSTR, Win32::Storage::FileSystem::MoveFileW};
    let from = from.canonicalize()?;
    let parent = to
        .parent()
        .ok_or(io::ErrorKind::InvalidInput)?
        .canonicalize()?;
    let to = parent.join(to.file_name().ok_or(io::ErrorKind::InvalidInput)?);
    let from: Vec<u16> = from.as_os_str().encode_wide().chain(Some(0)).collect();
    let to: Vec<u16> = to.as_os_str().encode_wide().chain(Some(0)).collect();
    // MoveFileW refuses an existing destination, including an empty directory.
    unsafe { MoveFileW(PCWSTR(from.as_ptr()), PCWSTR(to.as_ptr())) }.map_err(io::Error::other)
}

#[cfg(not(windows))]
pub(crate) fn publish_without_overwrite(from: &Path, to: &Path) -> io::Result<()> {
    fs::rename(from, to)
}

fn unpack(source: &Path, destination: Option<&Path>, password: &str) -> Result<PathBuf> {
    if !source.is_absolute() || !fs::metadata(source)?.is_file() {
        return Err("请选择一个压缩文件。".into());
    }
    let (format, stem) = Format::from_path(source)?;
    let parent = destination
        .or_else(|| source.parent())
        .ok_or("找不到输出目录。")?;
    if !parent.is_absolute() || !parent.is_dir() {
        return Err("输出目录不存在。".into());
    }
    let stage = tempfile::Builder::new()
        .prefix(".office-unpack-")
        .tempdir_in(parent)?;
    let file = File::open(source)?;
    match format {
        Format::Zip => unpack_zip(file, stage.path(), password)?,
        Format::SevenZip => unpack_7z(file, stage.path(), password)?,
        Format::Rar => unpack_rar(file, stage.path(), password)?,
        Format::Tar => unpack_tar(file, stage.path())?,
        Format::TarGz => {
            let mut decoded = MultiGzDecoder::new(file);
            unpack_tar(&mut decoded, stage.path())?;
            io::copy(&mut decoded, &mut io::sink())?;
        }
        Format::Gzip => {
            let mut decoded = MultiGzDecoder::new(file);
            io::copy(&mut decoded, &mut member_file(stage.path(), stem)?)?;
        }
    }
    finish_unpack(stage, parent, stem)
}

fn finish_unpack(stage: tempfile::TempDir, parent: &Path, stem: &str) -> Result<PathBuf> {
    for index in 0..10_000 {
        let name = if index == 0 {
            stem.to_owned()
        } else {
            format!("{stem} ({index})")
        };
        let output = parent.join(member_path(&name)?);
        if fs::symlink_metadata(&output).is_ok() {
            continue;
        }
        match publish_without_overwrite(stage.path(), &output) {
            Ok(()) => {
                let _ = stage.keep();
                return Ok(output);
            }
            Err(_) if fs::symlink_metadata(&output).is_ok() => continue,
            Err(error) => return Err(error.into()),
        }
    }
    Err("没有可用的解压文件夹名称。".into())
}


#[cfg(windows)]
#[no_mangle]
pub unsafe extern "C" fn pulse_office_unpack(
    source: *const u16,
    password: *const u16,
    result: *mut u16,
    capacity: usize,
) -> i32 {
    use std::os::windows::ffi::OsStringExt;
    use std::ffi::OsString;

    fn read_wide(ptr: *const u16) -> Option<std::ffi::OsString> {
        if ptr.is_null() { return None; }
        let mut len = 0usize;
        while len < 32767 && unsafe { *ptr.add(len) } != 0 { len += 1; }
        if len == 32767 { return None; }
        Some(OsString::from_wide(unsafe { std::slice::from_raw_parts(ptr, len) }))
    }
    fn write_wide(buffer: *mut u16, capacity: usize, value: &str) {
        if buffer.is_null() || capacity == 0 { return; }
        let utf16: Vec<u16> = value.encode_utf16().collect();
        let len = utf16.len().min(capacity - 1);
        unsafe {
            std::ptr::copy_nonoverlapping(utf16.as_ptr(), buffer, len);
            *buffer.add(len) = 0;
        }
    }

    let run = std::panic::catch_unwind(|| -> std::result::Result<String, String> {
        let path = read_wide(source).ok_or("无效的压缩包路径。")?;
        let pw = read_wide(password).ok_or("无效的密码。")?;
        let pw = pw.to_str().ok_or("密码无法转换为 Unicode。")?;
        let output = unpack(Path::new(&path), None, pw).map_err(|error| error.to_string())?;
        Ok(output.to_string_lossy().into_owned())
    });
    match run {
        Ok(Ok(path)) => { write_wide(result, capacity, &path); 0 }
        Ok(Err(error)) => { write_wide(result, capacity, &error); 1 }
        Err(_) => { write_wide(result, capacity, "解压时发生内部错误。"); 2 }
    }
}
