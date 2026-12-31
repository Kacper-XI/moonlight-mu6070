// Builds the signed, installable widget: node tools/package.mjs  ->  dist/Moonlight.wgt
//
// Needs build/release/moonlight-arm.nexe (tools/build-native.mjs) and the keys in signing/.
//
// Signing: TVs with Tizen 3.0 only accept an author certificate below the original "Tizen
// Developers Root". That authority ends on 2027-01-01, and its successor, which newer Tizen SDKs
// use, is refused by 2017 sets with "install failed[118]". So signing/author.* was issued below the
// original one before it ended. Keep these files: Tizen checks an expired certificate as of the
// middle of its lifetime, so they should stay usable, but they can't be made again after that date.
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const signing = path.join(root, 'signing');
const output = path.join(root, 'dist', 'Moonlight.wgt');

// Collect -----------------------------------------------------------------------------------
const files = new Map();
const web = path.join(root, 'web');
for (const entry of fs.readdirSync(web, { recursive: true, withFileTypes: true })) {
  if (!entry.isFile() || entry.name.startsWith('.')) continue;
  const full = path.join(entry.parentPath, entry.name);
  files.set(path.relative(web, full).split(path.sep).join('/'), fs.readFileSync(full));
}
files.set('nacl/moonlight.nexe', fs.readFileSync(path.join(root, 'build', 'release', 'moonlight-arm.nexe')));
files.set('nacl/moonlight.nmf', Buffer.from(JSON.stringify({ program: { arm: { url: 'moonlight.nexe' } } })));

// Sign --------------------------------------------------------------------------------------
const DSIG = 'http://www.w3.org/2000/09/xmldsig#';
const SHA512 = 'http://www.w3.org/2001/04/xmlenc#sha512';
const wrap = (buffer) => buffer.toString('base64').replace(/(.{76})(?=.)/g, '$1\n');
const digest = (data) => wrap(crypto.createHash('sha512').update(data).digest());

function readChain(name) {
  const pem = fs.readFileSync(path.join(signing, `${name}.crt`), 'utf8');
  return pem.match(/-----BEGIN[\s\S]+?-----END CERTIFICATE-----/g).map((c) => new crypto.X509Certificate(c));
}

// Everything is written in canonical form right away. Canonicalizing an inner element then only
// means adding the namespace declaration that it inherits from <Signature>.
function sign(id, role, chainName) {
  const key = crypto.createPrivateKey(fs.readFileSync(path.join(signing, `${chainName}.key`)));
  const chain = readChain(chainName);
  if (!chain[0].checkPrivateKey(key)) throw new Error(`signing/${chainName}.key doesn't belong to its certificate`);

  const property = (name, content) =>
    `<SignatureProperty Id="${name}" Target="#${id}">${content}</SignatureProperty>`;
  const object = (ns) => `<Object${ns} Id="prop"><SignatureProperties xmlns:dsp="http://www.w3.org/2009/xmldsig-properties">` +
    property('profile', '<dsp:Profile URI="http://www.w3.org/ns/widgets-digsig#profile"></dsp:Profile>') +
    property('role', `<dsp:Role URI="http://www.w3.org/ns/widgets-digsig#role-${role}"></dsp:Role>`) +
    property('identifier', '<dsp:Identifier></dsp:Identifier>') +
    '</SignatureProperties></Object>';
  const reference = (uri, data, transforms = '') => `<Reference URI="${uri}">\n${transforms}` +
    `<DigestMethod Algorithm="${SHA512}"></DigestMethod>\n<DigestValue>${digest(data)}</DigestValue>\n</Reference>\n`;

  const inherited = ` xmlns="${DSIG}"`;
  const signedInfo = (ns) => `<SignedInfo${ns}>\n` +
    '<CanonicalizationMethod Algorithm="http://www.w3.org/2001/10/xml-exc-c14n#"></CanonicalizationMethod>\n' +
    '<SignatureMethod Algorithm="http://www.w3.org/2001/04/xmldsig-more#rsa-sha512"></SignatureMethod>\n' +
    [...files.keys()].sort().map((name) => reference(encodeURIComponent(name), files.get(name))).join('') +
    reference('#prop', object(inherited),
      '<Transforms>\n<Transform Algorithm="http://www.w3.org/2006/12/xml-c14n11"></Transform>\n</Transforms>\n') +
    '</SignedInfo>';

  return Buffer.from(`<Signature xmlns="${DSIG}" Id="${id}">\n${signedInfo('')}\n` +
    `<SignatureValue>\n${wrap(crypto.sign('sha512', Buffer.from(signedInfo(inherited)), key))}\n</SignatureValue>\n` +
    `<KeyInfo>\n<X509Data>\n${chain.map((c) => `<X509Certificate>\n${wrap(c.raw)}\n</X509Certificate>\n`).join('')}` +
    `</X509Data>\n</KeyInfo>\n${object('')}\n</Signature>`);
}
// The distributor signature also covers the author's, so the order matters
files.set('author-signature.xml', sign('AuthorSignature', 'author', 'author'));
files.set('signature1.xml', sign('DistributorSignature', 'distributor', 'distributor'));

// Zip ---------------------------------------------------------------------------------------
function zip(entries) {
  const now = new Date();
  const stamp = Buffer.alloc(4);
  stamp.writeUInt16LE((now.getHours() << 11) | (now.getMinutes() << 5) | (now.getSeconds() >> 1), 0);
  stamp.writeUInt16LE(((now.getFullYear() - 1980) << 9) | ((now.getMonth() + 1) << 5) | now.getDate(), 2);
  const local = [], central = [];
  let offset = 0;
  for (const [name, data] of entries) {
    const packed = zlib.deflateRawSync(data, { level: 9 });
    const common = Buffer.alloc(26); // Shared by the local and the central header
    common.writeUInt16LE(20, 0);
    common.writeUInt16LE(8, 4);
    stamp.copy(common, 6);
    common.writeUInt32LE(zlib.crc32(data), 10);
    common.writeUInt32LE(packed.length, 14);
    common.writeUInt32LE(data.length, 18);
    common.writeUInt16LE(Buffer.byteLength(name), 22);
    const tail = Buffer.alloc(14);
    tail.writeUInt32LE((0o100644 << 16) >>> 0, 6);
    tail.writeUInt32LE(offset, 10);
    const entry = Buffer.concat([Buffer.from('PK\x03\x04'), common, Buffer.from(name), packed]);
    local.push(entry);
    central.push(Buffer.from('PK\x01\x02'), Buffer.from([20, 3]), common, tail, Buffer.from(name));
    offset += entry.length;
  }
  const directory = Buffer.concat(central);
  const end = Buffer.alloc(22);
  end.write('PK\x05\x06', 'latin1');
  end.writeUInt16LE(entries.size, 8);
  end.writeUInt16LE(entries.size, 10);
  end.writeUInt32LE(directory.length, 12);
  end.writeUInt32LE(offset, 16);
  return Buffer.concat([...local, directory, end]);
}

fs.mkdirSync(path.dirname(output), { recursive: true });
fs.writeFileSync(output, zip(files));
console.log(`${path.relative(root, output)}: ${files.size} files, ${(fs.statSync(output).size / 1048576).toFixed(1)} MB`);
