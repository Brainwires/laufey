// Copyright 2026 Brainwires. All rights reserved. MIT license.

//! Software P-256 keys for the platform authenticator's Linux keys
//! (`backend-common/src/platform_authenticator_linux.cc`), which seals the
//! scalar in the Secret Service and calls these to make a key, read its
//! public point and sign. RustCrypto's `p256` (already in this library for
//! libwebauthn's PIN protocol): keys from the OS's random source,
//! signatures RFC 6979 deterministic and low-S, over SHA-256 of the data.
//! Every secret this module holds is zeroized when dropped (`SigningKey`).
//! The C side is `laufey_webauthn_p256_*_fn` in
//! `backend-common/src/laufey_webauthn_abi.h`; each returns 1, or 0 for a
//! NULL pointer or a scalar that isn't a P-256 private key.

use p256::ecdsa::signature::Signer;
use p256::ecdsa::{Signature, SigningKey};
use p256::elliptic_curve::Generate;

/// The SEC1 uncompressed point (65 bytes) of `key`.
fn point_of(key: &SigningKey) -> [u8; 65] {
  let point = key.verifying_key().to_sec1_point(false);
  let mut out = [0u8; 65];
  out.copy_from_slice(point.as_bytes());
  out
}

fn key_of(scalar: &[u8]) -> Option<SigningKey> {
  SigningKey::from_slice(scalar).ok()
}

/// A new key: its scalar and point.
pub fn generate() -> ([u8; 32], [u8; 65]) {
  let key = SigningKey::generate();
  let mut scalar = [0u8; 32];
  scalar.copy_from_slice(&key.to_bytes());
  (scalar, point_of(&key))
}

/// The point of `scalar`, `None` for a scalar that isn't a key.
pub fn public_key(scalar: &[u8; 32]) -> Option<[u8; 65]> {
  key_of(scalar).map(|k| point_of(&k))
}

/// ECDSA over SHA-256(`data`), DER.
pub fn sign(scalar: &[u8; 32], data: &[u8]) -> Option<Vec<u8>> {
  let key = key_of(scalar)?;
  let signature: Signature = key.sign(data);
  // p256 leaves s as it comes (NORMALIZE_S is false): low-S, which every
  // verifier takes and some insist on.
  Some(signature.normalize_s().to_der().as_bytes().to_vec())
}

/// # Safety
/// `private_key` must point to 32 writable bytes and `public_key` to 65.
#[no_mangle]
pub unsafe extern "C" fn laufey_webauthn_p256_generate(
  private_key: *mut u8,
  public_key: *mut u8,
) -> u32 {
  if private_key.is_null() || public_key.is_null() {
    return 0;
  }
  let (mut scalar, point) = generate();
  std::ptr::copy_nonoverlapping(scalar.as_ptr(), private_key, 32);
  std::ptr::copy_nonoverlapping(point.as_ptr(), public_key, 65);
  scalar.fill(0);
  1
}

/// # Safety
/// `private_key` must point to 32 readable bytes and `public_key` to 65
/// writable ones.
#[no_mangle]
pub unsafe extern "C" fn laufey_webauthn_p256_public(
  private_key: *const u8,
  public_key: *mut u8,
) -> u32 {
  if private_key.is_null() || public_key.is_null() {
    return 0;
  }
  let scalar = &*(private_key as *const [u8; 32]);
  match self::public_key(scalar) {
    Some(point) => {
      std::ptr::copy_nonoverlapping(point.as_ptr(), public_key, 65);
      1
    }
    None => 0,
  }
}

/// # Safety
/// `private_key` must point to 32 readable bytes, `data` to `len` (any
/// pointer when `len` is 0), `der` to `*der_len` writable bytes.
#[no_mangle]
pub unsafe extern "C" fn laufey_webauthn_p256_sign(
  private_key: *const u8,
  data: *const u8,
  len: usize,
  der: *mut u8,
  der_len: *mut usize,
) -> u32 {
  if private_key.is_null()
    || der.is_null()
    || der_len.is_null()
    || (data.is_null() && len != 0)
  {
    return 0;
  }
  let scalar = &*(private_key as *const [u8; 32]);
  let bytes: &[u8] = if len == 0 {
    &[]
  } else {
    std::slice::from_raw_parts(data, len)
  };
  let Some(signature) = sign(scalar, bytes) else {
    return 0;
  };
  if signature.len() > *der_len {
    return 0;
  }
  std::ptr::copy_nonoverlapping(signature.as_ptr(), der, signature.len());
  *der_len = signature.len();
  1
}

#[cfg(test)]
mod tests {
  use super::*;
  use p256::ecdsa::signature::Verifier;
  use p256::ecdsa::VerifyingKey;

  #[test]
  fn a_signature_verifies_under_the_public_point() {
    let (scalar, point) = generate();
    assert_eq!(point[0], 0x04);
    assert_eq!(public_key(&scalar), Some(point));
    let der = sign(&scalar, b"authenticatorData || clientDataHash").unwrap();
    let signature = Signature::from_der(&der).unwrap();
    let verifying = VerifyingKey::from_sec1_bytes(&point).unwrap();
    assert!(verifying
      .verify(b"authenticatorData || clientDataHash", &signature)
      .is_ok());
    assert!(verifying.verify(b"other data", &signature).is_err());
    // Low-S.
    assert_eq!(signature.normalize_s(), signature);
    // RFC 6979: the same data, the same signature.
    assert_eq!(
      sign(&scalar, b"authenticatorData || clientDataHash").unwrap(),
      der
    );
  }

  #[test]
  fn an_invalid_scalar_is_refused() {
    assert_eq!(public_key(&[0u8; 32]), None);
    assert_eq!(sign(&[0xff; 32], b"x"), None);
  }

  #[test]
  fn the_c_entry_points() {
    let mut scalar = [0u8; 32];
    let mut point = [0u8; 65];
    unsafe {
      assert_eq!(
        laufey_webauthn_p256_generate(scalar.as_mut_ptr(), point.as_mut_ptr()),
        1
      );
      let mut again = [0u8; 65];
      assert_eq!(
        laufey_webauthn_p256_public(scalar.as_ptr(), again.as_mut_ptr()),
        1
      );
      assert_eq!(again, point);
      let mut der = [0u8; 72];
      let mut der_len = der.len();
      let data = b"data";
      assert_eq!(
        laufey_webauthn_p256_sign(
          scalar.as_ptr(),
          data.as_ptr(),
          data.len(),
          der.as_mut_ptr(),
          &mut der_len
        ),
        1
      );
      let signature = Signature::from_der(&der[..der_len]).unwrap();
      assert!(VerifyingKey::from_sec1_bytes(&point)
        .unwrap()
        .verify(data, &signature)
        .is_ok());
      // Too small a buffer, NULL pointers.
      let mut small = 8usize;
      assert_eq!(
        laufey_webauthn_p256_sign(
          scalar.as_ptr(),
          data.as_ptr(),
          data.len(),
          der.as_mut_ptr(),
          &mut small
        ),
        0
      );
      assert_eq!(
        laufey_webauthn_p256_generate(std::ptr::null_mut(), point.as_mut_ptr()),
        0
      );
      assert_eq!(
        laufey_webauthn_p256_public(std::ptr::null(), point.as_mut_ptr()),
        0
      );
    }
  }
}
