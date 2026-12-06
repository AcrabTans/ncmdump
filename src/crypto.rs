use std::ffi::c_void;
use std::ptr::{null, null_mut};

type Handle = *mut c_void;

unsafe extern "system" {
    fn BCryptOpenAlgorithmProvider(
        out: *mut Handle,
        algorithm: *const u16,
        provider: *const u16,
        flags: u32,
    ) -> i32;
    fn BCryptSetProperty(
        handle: Handle,
        name: *const u16,
        data: *const u8,
        size: u32,
        flags: u32,
    ) -> i32;
    fn BCryptGenerateSymmetricKey(
        algorithm: Handle,
        out: *mut Handle,
        object: *mut u8,
        object_len: u32,
        secret: *const u8,
        secret_len: u32,
        flags: u32,
    ) -> i32;
    fn BCryptDecrypt(
        key: Handle,
        input: *const u8,
        input_len: u32,
        padding: Handle,
        iv: *mut u8,
        iv_len: u32,
        out: *mut u8,
        out_len: u32,
        actual: *mut u32,
        flags: u32,
    ) -> i32;
    fn BCryptDestroyKey(key: Handle) -> i32;
    fn BCryptCloseAlgorithmProvider(algorithm: Handle, flags: u32) -> i32;
    fn CryptStringToBinaryA(
        text: *const u8,
        len: u32,
        flags: u32,
        output: *mut u8,
        written: *mut u32,
        skip: *mut u32,
        format: *mut u32,
    ) -> i32;
}

struct Algorithm(Handle);
struct Key(Handle);
impl Drop for Algorithm {
    fn drop(&mut self) {
        unsafe {
            BCryptCloseAlgorithmProvider(self.0, 0);
        }
    }
}
impl Drop for Key {
    fn drop(&mut self) {
        unsafe {
            BCryptDestroyKey(self.0);
        }
    }
}

fn check(code: i32) -> Result<(), String> {
    if code >= 0 {
        Ok(())
    } else {
        Err(format!("NCM 数据解密失败（0x{:08X}）", code as u32))
    }
}

pub fn decrypt(secret: &[u8; 16], encrypted: &[u8]) -> Result<Vec<u8>, String> {
    if encrypted.is_empty() || !encrypted.len().is_multiple_of(16) {
        return Err("NCM 加密块长度无效".into());
    }
    let mut algorithm = null_mut();
    let aes = crate::wide("AES");
    unsafe {
        check(BCryptOpenAlgorithmProvider(
            &mut algorithm,
            aes.as_ptr(),
            null(),
            0,
        ))?;
    }
    let algorithm = Algorithm(algorithm);
    let mode = crate::wide("ChainingMode");
    let ecb = crate::wide("ChainingModeECB");
    let mut key = null_mut();
    unsafe {
        check(BCryptSetProperty(
            algorithm.0,
            mode.as_ptr(),
            ecb.as_ptr().cast(),
            (ecb.len() * 2) as u32,
            0,
        ))?;
        check(BCryptGenerateSymmetricKey(
            algorithm.0,
            &mut key,
            null_mut(),
            0,
            secret.as_ptr(),
            16,
            0,
        ))?;
    }
    let key = Key(key);
    let mut result = vec![0; encrypted.len()];
    let mut written = 0;
    unsafe {
        check(BCryptDecrypt(
            key.0,
            encrypted.as_ptr(),
            encrypted.len() as u32,
            null_mut(),
            null_mut(),
            0,
            result.as_mut_ptr(),
            result.len() as u32,
            &mut written,
            1,
        ))?;
    }
    result.truncate(written as usize);
    Ok(result)
}

pub fn from_base64(data: &[u8]) -> Result<Vec<u8>, String> {
    if data.is_empty() {
        return Err("NCM 标签为空".into());
    }
    let mut decoded = vec![0; data.len()];
    let mut written = decoded.len() as u32;
    let status = unsafe {
        CryptStringToBinaryA(
            data.as_ptr(),
            data.len() as u32,
            1,
            decoded.as_mut_ptr(),
            &mut written,
            null_mut(),
            null_mut(),
        )
    };
    if status == 0 {
        return Err("NCM 标签编码无效".into());
    }
    decoded.truncate(written as usize);
    Ok(decoded)
}

pub fn audio_mask(key: &[u8]) -> [u8; 256] {
    let mut permutation = std::array::from_fn::<_, 256, _>(|index| index as u8);
    let mut cursor = 0_u8;
    for index in 0..256 {
        cursor = cursor
            .wrapping_add(permutation[index])
            .wrapping_add(key[index % key.len()]);
        permutation.swap(index, usize::from(cursor));
    }
    std::array::from_fn(|index| {
        let step = (index as u8).wrapping_add(1);
        let first = permutation[usize::from(step)];
        let second = permutation[usize::from(step.wrapping_add(first))];
        permutation[usize::from(first.wrapping_add(second))]
    })
}
