// Interfaccia C minima sulla libreria lepton_jpeg, per il banco di prova.
use lepton_jpeg::{DEFAULT_THREAD_POOL, EnabledFeatures, decode_lepton, encode_lepton};
use std::io::Cursor;

unsafe fn hand(v: Vec<u8>, out: *mut *mut u8, n: *mut usize) {
    let b = v.into_boxed_slice();
    unsafe {
        *n = b.len();
        *out = Box::into_raw(b) as *mut u8;
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lep_compress(p: *const u8, len: usize, partitions: u32, out: *mut *mut u8, n: *mut usize) -> i32 {
    let input = unsafe { std::slice::from_raw_parts(p, len) };
    let mut f = EnabledFeatures::compat_lepton_vector_write();
    f.max_partitions = partitions;
    let mut w = Cursor::new(Vec::new());
    match encode_lepton(&mut Cursor::new(input), &mut w, &f, &DEFAULT_THREAD_POOL) {
        Ok(_) => {
            unsafe { hand(w.into_inner(), out, n) };
            0
        }
        Err(_) => 1,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lep_decompress(p: *const u8, len: usize, out: *mut *mut u8, n: *mut usize) -> i32 {
    let input = unsafe { std::slice::from_raw_parts(p, len) };
    let mut w = Vec::new();
    match decode_lepton(&mut Cursor::new(input), &mut w, &EnabledFeatures::compat_lepton_vector_read(), &DEFAULT_THREAD_POOL) {
        Ok(_) => {
            unsafe { hand(w, out, n) };
            0
        }
        Err(_) => 1,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn lep_free(p: *mut u8, n: usize) {
    drop(unsafe { Box::from_raw(std::ptr::slice_from_raw_parts_mut(p, n)) });
}
