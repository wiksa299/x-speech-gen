use std::{ptr, slice};
use windows_sys::Win32::{
    Foundation::{GlobalFree, HGLOBAL, HWND},
    System::{
        DataExchange::{
            CloseClipboard, EmptyClipboard, GetClipboardData, OpenClipboard, SetClipboardData,
        },
        Memory::{GMEM_MOVEABLE, GlobalAlloc, GlobalLock, GlobalSize, GlobalUnlock},
        Ole::CF_UNICODETEXT,
    },
    UI::WindowsAndMessaging::{CreateWindowExW, DestroyWindow, HWND_MESSAGE},
};

const FORMAT: u32 = CF_UNICODETEXT as u32;
pub const MAX_BYTES: usize = 128 * 1024;

struct Clipboard;
impl Clipboard {
    fn open(owner: HWND) -> Option<Self> {
        (unsafe { OpenClipboard(owner) } != 0).then_some(Self)
    }
}
impl Drop for Clipboard {
    fn drop(&mut self) {
        unsafe { CloseClipboard() };
    }
}

struct Owner(HWND);
impl Drop for Owner {
    fn drop(&mut self) {
        unsafe { DestroyWindow(self.0) };
    }
}

struct Locked(HGLOBAL);
impl Drop for Locked {
    fn drop(&mut self) {
        unsafe { GlobalUnlock(self.0) };
    }
}

pub fn copy(text: &str) -> bool {
    if text.contains('\0') || text.len() > MAX_BYTES {
        return false;
    }
    let text: Vec<u16> = text.encode_utf16().chain([0]).collect();
    // The message-only window owns the clipboard while it is being changed.
    let window = unsafe {
        CreateWindowExW(
            0,
            windows_sys::w!("Static"),
            ptr::null(),
            0,
            0,
            0,
            0,
            0,
            HWND_MESSAGE,
            ptr::null_mut(),
            ptr::null_mut(),
            ptr::null(),
        )
    };
    if window.is_null() {
        return false;
    }
    let owner = Owner(window);
    let Some(_clipboard) = Clipboard::open(owner.0) else {
        return false;
    };
    let memory = unsafe { GlobalAlloc(GMEM_MOVEABLE, text.len() * size_of::<u16>()) };
    if memory.is_null() {
        return false;
    }
    // Clipboard ownership transfers only after SetClipboardData succeeds.
    let buffer = unsafe { GlobalLock(memory) }.cast::<u16>();
    if !buffer.is_null() {
        unsafe {
            ptr::copy_nonoverlapping(text.as_ptr(), buffer, text.len());
            GlobalUnlock(memory);
            if EmptyClipboard() != 0 && !SetClipboardData(FORMAT, memory).is_null() {
                return true;
            }
        }
    }
    unsafe { GlobalFree(memory) };
    false
}

pub fn paste() -> Option<String> {
    let _clipboard = Clipboard::open(ptr::null_mut())?;
    let memory = unsafe { GetClipboardData(FORMAT) };
    if memory.is_null() {
        return None;
    }
    let buffer = unsafe { GlobalLock(memory) }.cast::<u16>();
    if buffer.is_null() {
        return None;
    }
    let _locked = Locked(memory);
    // The global handle keeps this buffer valid until it is unlocked.
    let units = (unsafe { GlobalSize(memory) } / size_of::<u16>()).min(MAX_BYTES + 1);
    let text = unsafe { slice::from_raw_parts(buffer, units) };
    let end = text.iter().position(|&unit| unit == 0)?;
    let result = String::from_utf16(&text[..end]).ok()?;
    (result.len() <= MAX_BYTES).then_some(result)
}
