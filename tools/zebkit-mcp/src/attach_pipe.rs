//! Local Windows transport for the host-owned adapter.
use std::io;

pub fn connect(path: &str) -> io::Result<std::fs::File> {
    use std::os::windows::fs::OpenOptionsExt;
    let name = path.strip_prefix(r"\\.\pipe\").unwrap_or("");
    if name.is_empty() || name.contains(['/', '\\']) || matches!(name, "." | "..") {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "expected a local named pipe",
        ));
    }
    // Restrict the server to identifying this client (SECURITY_IDENTIFICATION).
    std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .security_qos_flags(0x10000)
        .open(path)
}

#[cfg(test)]
mod tests {
    use super::connect;
    use std::ffi::c_void;
    use std::fs::File;
    use std::io::{BufRead, BufReader, Error, ErrorKind, Write};
    use std::os::windows::io::{AsRawHandle, FromRawHandle};
    use std::ptr::null_mut;

    #[link(name = "kernel32")]
    extern "system" {
        fn CreateNamedPipeW(
            name: *const u16,
            access: u32,
            mode: u32,
            instances: u32,
            output: u32,
            input: u32,
            timeout: u32,
            security: *mut c_void,
        ) -> *mut c_void;
        fn ConnectNamedPipe(pipe: *mut c_void, overlapped: *mut c_void) -> i32;
    }

    #[test]
    fn rejects_nonlocal_paths() {
        for path in [
            r"\\host\pipe\test",
            r"\\.\pipe\",
            r"\\.\pipe\..",
            r"\\.\pipe\a\b",
            "test",
        ] {
            assert_eq!(connect(path).unwrap_err().kind(), ErrorKind::InvalidInput);
        }
    }

    #[test]
    fn repeated_duplex_exchange() {
        let path = format!(r"\\.\pipe\zebkit-test-{}", std::process::id());
        let wide: Vec<_> = path.encode_utf16().chain([0]).collect();
        // A single synchronous, local-only, duplex byte pipe.
        let handle = unsafe { CreateNamedPipeW(wide.as_ptr(), 3, 8, 1, 4096, 4096, 0, null_mut()) };
        assert_ne!(handle as isize, -1, "{}", Error::last_os_error());
        let server = unsafe { File::from_raw_handle(handle) };
        let peer = std::thread::spawn(move || {
            if unsafe { ConnectNamedPipe(server.as_raw_handle(), null_mut()) } == 0 {
                // The client may have connected between creation and this call.
                assert_eq!(Error::last_os_error().raw_os_error(), Some(535));
            }
            let mut pipe = BufReader::new(server);
            for index in 0..2 {
                let mut request = String::new();
                pipe.read_line(&mut request).unwrap();
                assert_eq!(request, format!("request {index}\n"));
                pipe.get_mut().write_all(b"response ").unwrap();
                writeln!(pipe.get_mut(), "{index}").unwrap();
            }
        });
        let mut pipe = BufReader::new(connect(&path).unwrap());
        for index in 0..2 {
            writeln!(pipe.get_mut(), "request {index}").unwrap();
            let mut response = String::new();
            pipe.read_line(&mut response).unwrap();
            assert_eq!(response, format!("response {index}\n"));
        }
        peer.join().unwrap();
    }
}
