// Checks a .wgt the way Tizen does before installing it: node tools/verify-package.mjs <file.wgt>
//
// Every file has to be referenced with the right digest, both signatures have to be valid, and the
// certificate chains have to end at an authority that 2017 TVs trust, at the time that Tizen uses.
import crypto from 'node:crypto';
import fs from 'node:fs';
import zlib from 'node:zlib';

const file = process.argv[2];
const zip = fs.readFileSync(file);
const problems = [];
const expect = (ok, message) => ok || problems.push(message);

// Unzip through the central directory
const files = new Map();
const end = zip.lastIndexOf(Buffer.from('PK\x05\x06'));
for (let i = 0, at = zip.readUInt32LE(end + 16); i < zip.readUInt16LE(end + 10); i++) {
  const method = zip.readUInt16LE(at + 10), crc = zip.readUInt32LE(at + 16), packed = zip.readUInt32LE(at + 20);
  const [nameLength, extra, comment] = [28, 30, 32].map((o) => zip.readUInt16LE(at + o));
  const local = zip.readUInt32LE(at + 42);
  const name = zip.toString('utf8', at + 46, at + 46 + nameLength);
  const start = local + 30 + zip.readUInt16LE(local + 26) + zip.readUInt16LE(local + 28);
  const raw = zip.subarray(start, start + packed);
  if (!name.endsWith('/')) {
    const data = method === 8 ? zlib.inflateRawSync(raw) : raw;
    expect(zlib.crc32(data) === crc, `${name}: damaged`);
    files.set(name, data);
  }
  at += 46 + nameLength + extra + comment;
}

const DSIG = 'http://www.w3.org/2000/09/xmldsig#';
const HASH = {
  'http://www.w3.org/2001/04/xmlenc#sha512': 'sha512', 'http://www.w3.org/2001/04/xmldsig-more#rsa-sha512': 'sha512',
  'http://www.w3.org/2001/04/xmlenc#sha256': 'sha256', 'http://www.w3.org/2001/04/xmldsig-more#rsa-sha256': 'sha256',
};
// SHA-1 fingerprints from ca-certificates-tizen
const ROOTS = {
  'author-signature.xml': { cn: 'Tizen Developers Root', fp: 'D4:C0:91:D8:DE:C4:16:D2:44:0E:AA:B6:E4:CD:F8:AD:6A:F4:36:4C' },
  'signature1.xml': { cn: 'Tizen Public Distributor Root CA', fp: '04:C5:A6:1D:75:BB:F5:5C:0F:A2:66:F6:09:4D:9B:2B:5F:3B:44:AE' },
};
const cn = (name) => name.match(/CN=(.*)/)[1];
const roots = fs.readFileSync(new URL('../signing/roots.pem', import.meta.url), 'utf8')
  .match(/-----BEGIN[\s\S]+?-----END CERTIFICATE-----/g).map((c) => new crypto.X509Certificate(c));

for (const name of ['author-signature.xml', 'signature1.xml']) {
  const xml = files.get(name)?.toString();
  if (!xml) {
    problems.push(`${name}: missing`);
    continue;
  }
  const inherit = (tag) => xml.match(new RegExp(`<${tag}[ >][\\s\\S]*</${tag}>`))[0].replace(`<${tag}`, `<${tag} xmlns="${DSIG}"`);
  const signedInfo = inherit('SignedInfo');

  const covered = new Set();
  for (const [, uri, body] of signedInfo.matchAll(/<Reference URI="([^"]*)">([\s\S]*?)<\/Reference>/g)) {
    const target = decodeURIComponent(uri);
    const data = uri === '#prop' ? inherit('Object') : files.get(target);
    const hash = HASH[body.match(/DigestMethod Algorithm="([^"]*)"/)[1]];
    const value = body.match(/<DigestValue>([\s\S]*?)<\/DigestValue>/)[1].replace(/\s/g, '');
    if (expect(data !== undefined, `${name}: refers to missing ${target}`) === true) {
      expect(crypto.createHash(hash).update(data).digest('base64') === value, `${name}: wrong digest for ${target}`);
    }
    covered.add(target);
  }
  for (const f of files.keys()) {
    if (f === name || f === 'signature1.xml') continue;
    expect(covered.has(f), `${name}: doesn't cover ${f}`);
  }

  const chain = [...xml.matchAll(/<X509Certificate>([\s\S]*?)<\/X509Certificate>/g)]
    .map((m) => new crypto.X509Certificate(Buffer.from(m[1], 'base64')));
  const method = HASH[signedInfo.match(/SignatureMethod Algorithm="([^"]*)"/)[1]];
  const value = Buffer.from(xml.match(/<SignatureValue>([\s\S]*?)<\/SignatureValue>/)[1], 'base64');
  expect(crypto.verify(method, Buffer.from(signedInfo), chain[0].publicKey, value), `${name}: signature is invalid`);

  const trusted = roots.find((r) => r.fingerprint === ROOTS[name].fp);
  const full = [...chain, trusted];
  for (let i = 0; i < full.length - 1; i++) {
    expect(full[i].issuer === full[i + 1].subject && full[i].verify(full[i + 1].publicKey),
      `${name}: "${cn(full[i].subject)}" wasn't issued by "${cn(full[i + 1].subject)}"`);
  }
  // cert-svc: an expired signer is checked as of the middle of its lifetime
  const from = Date.parse(chain[0].validFrom), to = Date.parse(chain[0].validTo);
  for (const [when, now] of [['now', Date.now()], ['in five years', Date.now() + 5 * 365 * 864e5]]) {
    expect(now >= from, `${name}: signer certificate isn't valid yet`);
    const at = now > to ? (from + to) / 2 : now;
    const bad = full.find((c) => at < Date.parse(c.validFrom) || at > Date.parse(c.validTo));
    expect(!bad, `${name}: "${bad && cn(bad.subject)}" is out of date when installing ${when}`);
  }
  console.log(`${name}: ${covered.size - 1} files, ${full.map((c) => cn(c.subject)).join(' < ')}`);
}

const config = files.get('config.xml')?.toString() ?? '';
expect(/<tizen:application id="[0-9A-Za-z]{10}\.[0-9A-Za-z]+" package="[0-9A-Za-z]{10}"/.test(config), 'config.xml: malformed application id');
for (const ref of [config.match(/<content src="([^"]*)"/)?.[1], config.match(/<icon src="([^"]*)"/)?.[1]]) {
  expect(files.has(ref), `config.xml: refers to missing ${ref}`);
}

if (problems.length) {
  console.error(problems.map((p) => `  ${p}`).join('\n') + `\n${file}: NOT valid`);
  process.exit(1);
}
console.log(`${file}: valid`);
