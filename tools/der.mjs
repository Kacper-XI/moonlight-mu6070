// Just enough DER to issue the author certificate without needing OpenSSL.
import crypto from 'node:crypto';

const tlv = (tag, ...parts) => {
  const body = Buffer.concat(parts);
  const n = body.length;
  const len = n < 128 ? [n] : n < 256 ? [0x81, n] : [0x82, n >> 8, n & 255];
  return Buffer.concat([Buffer.from([tag, ...len]), body]);
};
const seq = (...p) => tlv(0x30, ...p);
const set = (...p) => tlv(0x31, ...p);
const oid = (dotted) => {
  const [a, b, ...rest] = dotted.split('.').map(Number);
  const bytes = [a * 40 + b];
  for (const n of rest) {
    const chunk = [n & 127];
    for (let v = n >> 7; v; v >>= 7) chunk.unshift((v & 127) | 128);
    bytes.push(...chunk);
  }
  return tlv(0x06, Buffer.from(bytes));
};
const bool = (v) => tlv(0x01, Buffer.from([v ? 0xff : 0]));
const time = (d) => tlv(0x17, Buffer.from(d.toISOString().replace(/[-:T]/g, '').slice(2, 14) + 'Z'));

// The DER of a certificate's subject, needed byte for byte as the issuer of the new one
export function subjectOf(der) {
  const read = (at) => {
    let len = der[at + 1], head = 2;
    if (len & 0x80) {
      const n = len & 0x7f;
      len = der.readUIntBE(at + 2, n);
      head += n;
    }
    return { start: at, body: at + head, end: at + head + len };
  };
  let at = read(read(0).body).body;     // Certificate > TBSCertificate
  if (der[at] === 0xa0) at = read(at).end; // version
  for (let i = 0; i < 4; i++) at = read(at).end; // serial, algorithm, issuer, validity
  const subject = read(at);
  return der.subarray(subject.start, subject.end);
}

export function issueCertificate({ commonName, publicKey, issuerDer, issuerKey, notBefore, notAfter }) {
  const algorithm = seq(oid('1.2.840.113549.1.1.13'), tlv(0x05)); // sha512WithRSAEncryption
  const serial = crypto.randomBytes(8);
  serial[0] = (serial[0] & 0x7f) | 0x40; // Positive and without leading zeros
  const extension = (id, critical, value) => seq(oid(id), ...(critical ? [bool(true)] : []), tlv(0x04, value));
  const tbs = seq(
    tlv(0xa0, tlv(0x02, Buffer.from([2]))), // v3
    tlv(0x02, serial),
    algorithm,
    subjectOf(issuerDer),
    seq(time(notBefore), time(notAfter)),
    seq(set(seq(oid('2.5.4.3'), tlv(0x0c, Buffer.from(commonName))))),
    publicKey.export({ type: 'spki', format: 'der' }),
    tlv(0xa3, seq(
      extension('2.5.29.19', true, seq()),                                   // Not a CA
      extension('2.5.29.15', false, tlv(0x03, Buffer.from([7, 0x80]))),      // Digital signature
      extension('2.5.29.37', false, seq(oid('1.3.6.1.5.5.7.3.3'))),          // Code signing
    )),
  );
  const signature = crypto.sign('sha512', tbs, issuerKey);
  return seq(tbs, algorithm, tlv(0x03, Buffer.from([0]), signature));
}
