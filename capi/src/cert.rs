// Copyright 2026 Brainwires. All rights reserved. MIT license.

//! Zero-dependency X.509 DER certificate parser + SHA-256 fingerprint + PEM
//! encoder used to present uniform TLS certificate details across WKWebView,
//! WebKitGTK, WebView2, and CEF.

/// Parsed fields of a single X.509 certificate.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParsedCertificate {
  pub subject: String,
  pub issuer: String,
  pub valid_from_ms: i64,
  pub valid_to_ms: i64,
  pub sha256_fingerprint: String,
  pub pem: String,
}

/// Decodes standard Base64 (ignoring ASCII whitespace).
pub fn base64_decode(input: &str) -> Option<Vec<u8>> {
  let mut out = Vec::with_capacity((input.len() * 3) / 4);
  let mut buf: u32 = 0;
  let mut bits: u32 = 0;
  for &b in input.as_bytes() {
    if b.is_ascii_whitespace() {
      continue;
    }
    if b == b'=' {
      break;
    }
    let val = match b {
      b'A'..=b'Z' => (b - b'A') as u32,
      b'a'..=b'z' => (b - b'a' + 26) as u32,
      b'0'..=b'9' => (b - b'0' + 52) as u32,
      b'+' => 62,
      b'/' => 63,
      _ => return None,
    };
    buf = (buf << 6) | val;
    bits += 6;
    if bits >= 8 {
      bits -= 8;
      out.push(((buf >> bits) & 0xff) as u8);
    }
  }
  Some(out)
}

/// Encodes bytes as standard Base64.
pub fn base64_encode(bytes: &[u8]) -> String {
  const TABLE: &[u8; 64] =
    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
  for chunk in bytes.chunks(3) {
    let b0 = chunk[0] as u32;
    let b1 = if chunk.len() > 1 { chunk[1] as u32 } else { 0 };
    let b2 = if chunk.len() > 2 { chunk[2] as u32 } else { 0 };
    let n = (b0 << 16) | (b1 << 8) | b2;
    out.push(TABLE[((n >> 18) & 0x3f) as usize] as char);
    out.push(TABLE[((n >> 12) & 0x3f) as usize] as char);
    out.push(if chunk.len() > 1 {
      TABLE[((n >> 6) & 0x3f) as usize] as char
    } else {
      '='
    });
    out.push(if chunk.len() > 2 {
      TABLE[(n & 0x3f) as usize] as char
    } else {
      '='
    });
  }
  out
}

/// Pure-Rust FIPS 180-4 SHA-256.
pub fn sha256(data: &[u8]) -> [u8; 32] {
  const K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  ];
  let mut h: [u32; 8] = [
    0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c,
    0x1f83d9ab, 0x5be0cd19,
  ];
  let bit_len = (data.len() as u64).wrapping_mul(8);
  let mut msg = Vec::with_capacity(data.len() + 72);
  msg.extend_from_slice(data);
  msg.push(0x80);
  while (msg.len() % 64) != 56 {
    msg.push(0);
  }
  msg.extend_from_slice(&bit_len.to_be_bytes());

  for block in msg.as_chunks::<64>().0 {
    let mut w = [0u32; 64];
    for i in 0..16 {
      w[i] = u32::from_be_bytes([
        block[4 * i],
        block[4 * i + 1],
        block[4 * i + 2],
        block[4 * i + 3],
      ]);
    }
    for i in 16..64 {
      let s0 = w[i - 15].rotate_right(7)
        ^ w[i - 15].rotate_right(18)
        ^ (w[i - 15] >> 3);
      let s1 = w[i - 2].rotate_right(17)
        ^ w[i - 2].rotate_right(19)
        ^ (w[i - 2] >> 10);
      w[i] = w[i - 16]
        .wrapping_add(s0)
        .wrapping_add(w[i - 7])
        .wrapping_add(s1);
    }
    let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh] = h;
    for i in 0..64 {
      let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
      let ch = (e & f) ^ ((!e) & g);
      let t1 = hh
        .wrapping_add(s1)
        .wrapping_add(ch)
        .wrapping_add(K[i])
        .wrapping_add(w[i]);
      let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
      let maj = (a & b) ^ (a & c) ^ (b & c);
      let t2 = s0.wrapping_add(maj);
      hh = g;
      g = f;
      f = e;
      e = d.wrapping_add(t1);
      d = c;
      c = b;
      b = a;
      a = t1.wrapping_add(t2);
    }
    h[0] = h[0].wrapping_add(a);
    h[1] = h[1].wrapping_add(b);
    h[2] = h[2].wrapping_add(c);
    h[3] = h[3].wrapping_add(d);
    h[4] = h[4].wrapping_add(e);
    h[5] = h[5].wrapping_add(f);
    h[6] = h[6].wrapping_add(g);
    h[7] = h[7].wrapping_add(hh);
  }
  let mut digest = [0u8; 32];
  for (i, word) in h.iter().enumerate() {
    digest[4 * i..4 * i + 4].copy_from_slice(&word.to_be_bytes());
  }
  digest
}

pub fn format_sha256_fingerprint(der: &[u8]) -> String {
  let d = sha256(der);
  let mut out = String::with_capacity(32 * 3 - 1);
  for (i, b) in d.iter().enumerate() {
    if i > 0 {
      out.push(':');
    }
    const HEX: &[u8; 16] = b"0123456789ABCDEF";
    out.push(HEX[(b >> 4) as usize] as char);
    out.push(HEX[(b & 0x0f) as usize] as char);
  }
  out
}

pub fn der_to_pem(der: &[u8]) -> String {
  let b64 = base64_encode(der);
  let mut out = String::with_capacity(b64.len() + 64);
  out.push_str("-----BEGIN CERTIFICATE-----\n");
  for chunk in b64.as_bytes().chunks(64) {
    out.push_str(std::str::from_utf8(chunk).unwrap_or(""));
    out.push('\n');
  }
  out.push_str("-----END CERTIFICATE-----");
  out
}

/// Reads one ASN.1 DER TLV: returns `(tag, value_slice, rest_slice)`.
fn read_tlv(input: &[u8]) -> Option<(u8, &[u8], &[u8])> {
  let (&tag, rest) = input.split_first()?;
  let (&len_byte, rest) = rest.split_first()?;
  let (len, rest) = if len_byte & 0x80 == 0 {
    (len_byte as usize, rest)
  } else {
    let count = (len_byte & 0x7f) as usize;
    if count == 0 || count > 4 || rest.len() < count {
      return None;
    }
    let mut len: usize = 0;
    for &b in &rest[..count] {
      len = (len << 8) | (b as usize);
    }
    (len, &rest[count..])
  };
  if rest.len() < len {
    return None;
  }
  Some((tag, &rest[..len], &rest[len..]))
}

fn oid_label(oid: &[u8]) -> Option<&'static str> {
  // 2.5.4.* (X.520 attributes: prefix 0x55, 0x04)
  match oid {
    [0x55, 0x04, 0x03] => Some("CN"),
    [0x55, 0x04, 0x06] => Some("C"),
    [0x55, 0x04, 0x07] => Some("L"),
    [0x55, 0x04, 0x08] => Some("ST"),
    [0x55, 0x04, 0x0a] => Some("O"),
    [0x55, 0x04, 0x0b] => Some("OU"),
    [0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x01] => Some("E"),
    _ => None,
  }
}

fn parse_name(seq_body: &[u8]) -> String {
  let mut parts = Vec::new();
  let mut cur = seq_body;
  while !cur.is_empty() {
    let Some((tag, set_body, rest)) = read_tlv(cur) else {
      break;
    };
    cur = rest;
    if tag != 0x31 {
      continue;
    }
    let mut rdn_cur = set_body;
    while !rdn_cur.is_empty() {
      let Some((s_tag, attr_body, rdn_rest)) = read_tlv(rdn_cur) else {
        break;
      };
      rdn_cur = rdn_rest;
      if s_tag != 0x30 {
        continue;
      }
      let Some((o_tag, oid, after_oid)) = read_tlv(attr_body) else {
        continue;
      };
      if o_tag != 0x06 {
        continue;
      }
      let Some((v_tag, val, _)) = read_tlv(after_oid) else {
        continue;
      };
      let text = if v_tag == 0x1e && val.len().is_multiple_of(2) {
        // BMPString (UTF-16BE)
        let u16s: Vec<u16> = val
          .as_chunks::<2>()
          .0
          .iter()
          .map(|c| u16::from_be_bytes(*c))
          .collect();
        String::from_utf16_lossy(&u16s)
      } else {
        String::from_utf8_lossy(val).into_owned()
      };
      if let Some(lbl) = oid_label(oid) {
        parts.push(format!("{lbl}={text}"));
      }
    }
  }
  parts.join(", ")
}

/// Converts a civil UTC date/time to Unix epoch milliseconds (Howard Hinnant's algorithm).
fn utc_to_epoch_ms(y: i64, m: i64, d: i64, hh: i64, mm: i64, ss: i64) -> i64 {
  let y_adj = if m <= 2 { y - 1 } else { y };
  let era = y_adj.div_euclid(400);
  let yoe = y_adj - era * 400;
  let doy = (153 * (m + if m > 2 { -3 } else { 9 }) + 2) / 5 + d - 1;
  let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  let days = era * 146097 + doe - 719468;
  (days * 86400 + hh * 3600 + mm * 60 + ss) * 1000
}

fn parse_asn1_time_ms(tag: u8, bytes: &[u8]) -> Option<i64> {
  let s = std::str::from_utf8(bytes).ok()?;
  let digit2 = |i: usize| -> Option<i64> { s.get(i..i + 2)?.parse().ok() };
  match tag {
    // UTCTime: YYMMDDHHMMSSZ
    0x17 if s.len() >= 13 => {
      let yy = digit2(0)?;
      let year = if yy >= 50 { 1900 + yy } else { 2000 + yy };
      let month = digit2(2)?;
      let day = digit2(4)?;
      let hh = digit2(6)?;
      let mm = digit2(8)?;
      let ss = digit2(10)?;
      Some(utc_to_epoch_ms(year, month, day, hh, mm, ss))
    }
    // GeneralizedTime: YYYYMMDDHHMMSSZ
    0x18 if s.len() >= 15 => {
      let year: i64 = s.get(0..4)?.parse().ok()?;
      let month = digit2(4)?;
      let day = digit2(6)?;
      let hh = digit2(8)?;
      let mm = digit2(10)?;
      let ss = digit2(12)?;
      Some(utc_to_epoch_ms(year, month, day, hh, mm, ss))
    }
    _ => None,
  }
}

/// Parses an X.509 certificate in DER format into [`ParsedCertificate`].
/// Always computes the SHA-256 fingerprint and PEM even if ASN.1 fields are
/// partial; returns `None` only if `der` is empty.
pub fn parse_der_certificate(der: &[u8]) -> Option<ParsedCertificate> {
  if der.is_empty() {
    return None;
  }
  let sha256_fingerprint = format_sha256_fingerprint(der);
  let pem = der_to_pem(der);
  let mut subject = String::new();
  let mut issuer = String::new();
  let mut valid_from_ms = 0i64;
  let mut valid_to_ms = 0i64;

  // Certificate ::= SEQUENCE { tbsCertificate, signatureAlgorithm, signatureValue }
  if let Some((0x30, cert_body, _)) = read_tlv(der) {
    if let Some((0x30, tbs, _)) = read_tlv(cert_body) {
      let mut cur = tbs;
      // Optional [0] EXPLICIT version
      if let Some((0xa0, _, rest)) = read_tlv(cur) {
        cur = rest;
      }
      // serialNumber (INTEGER)
      if let Some((_, _, rest)) = read_tlv(cur) {
        cur = rest;
        // signature (AlgorithmIdentifier)
        if let Some((_, _, rest)) = read_tlv(cur) {
          cur = rest;
          // issuer (Name)
          if let Some((0x30, iss_body, rest)) = read_tlv(cur) {
            issuer = parse_name(iss_body);
            cur = rest;
            // validity (SEQUENCE { notBefore, notAfter })
            if let Some((0x30, val_body, rest)) = read_tlv(cur) {
              if let Some((t1, b1, r1)) = read_tlv(val_body) {
                valid_from_ms = parse_asn1_time_ms(t1, b1).unwrap_or(0);
                if let Some((t2, b2, _)) = read_tlv(r1) {
                  valid_to_ms = parse_asn1_time_ms(t2, b2).unwrap_or(0);
                }
              }
              cur = rest;
              // subject (Name)
              if let Some((0x30, subj_body, _)) = read_tlv(cur) {
                subject = parse_name(subj_body);
              }
            }
          }
        }
      }
    }
  }

  Some(ParsedCertificate {
    subject,
    issuer,
    valid_from_ms,
    valid_to_ms,
    sha256_fingerprint,
    pem,
  })
}

#[cfg(test)]
mod tests {
  use super::*;

  #[test]
  fn sha256_matches_nist_abc() {
    let got = format_sha256_fingerprint(b"abc");
    assert_eq!(
      got,
      "BA:78:16:BF:8F:01:CF:EA:41:41:40:DE:5D:AE:22:23:B0:03:61:A3:96:17:7A:9C:B4:10:FF:61:F2:00:15:AD"
    );
  }

  #[test]
  fn base64_roundtrip() {
    let raw = b"hello world\x00\xff\x01";
    let enc = base64_encode(raw);
    assert_eq!(base64_decode(&enc).as_deref(), Some(raw.as_slice()));
  }

  #[test]
  fn asn1_time_utc_and_generalized() {
    assert_eq!(
      parse_asn1_time_ms(0x17, b"260101000000Z"),
      Some(1767225600000)
    );
    assert_eq!(
      parse_asn1_time_ms(0x18, b"20260101000000Z"),
      Some(1767225600000)
    );
  }
}
