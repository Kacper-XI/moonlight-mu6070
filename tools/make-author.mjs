// Issues signing/author.key and signing/author.crt: node tools/make-author.mjs <certificate-generator folder>
//
// Uses the developer authority that Tizen's SDK ships for this purpose. Only needed once. An app
// can only be updated by packages from the same author, so existing files are never replaced.
import crypto from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { issueCertificate } from './der.mjs';

const signing = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', 'signing');
const authority = path.join(process.argv[2] ?? '', 'certificates', 'developer');
const crt = path.join(signing, 'author.crt');
if (fs.existsSync(crt)) throw new Error('signing/author.crt already exists');

// The authority below the root that 2017 TVs trust. The SDK's own copy has been replaced by the
// successor they refuse, but both have the same key.
const ca = new crypto.X509Certificate(fs.readFileSync(path.join(signing, 'developer-ca-2012.crt')));
const passphrase = fs.readFileSync(path.join(authority, 'conf.ini'), 'utf8').match(/PASSWD_OF_ISSUER_FOR_DEV=(\S+)/)[1];
const issuerKey = crypto.createPrivateKey({
  key: fs.readFileSync(path.join(authority, 'tizen-developer-ca-privatekey.pem')), passphrase,
});
if (!ca.checkPrivateKey(issuerKey)) throw new Error('This private key doesn\'t belong to the authority');

const notBefore = new Date(Date.now() - 2 * 864e5); // Some slack for TVs whose clock is behind
const notAfter = new Date(ca.validTo);
if (notBefore >= notAfter) throw new Error(`The authority ended on ${ca.validTo}. Use the existing author files.`);

const { publicKey, privateKey } = crypto.generateKeyPairSync('rsa', { modulusLength: 2048 });
const der = issueCertificate({ commonName: 'Moonlight MU6070', publicKey, issuerDer: ca.raw, issuerKey, notBefore, notAfter });
const cert = new crypto.X509Certificate(der);
if (!cert.verify(ca.publicKey) || !cert.checkIssued(ca)) throw new Error('Issued an invalid certificate');

fs.writeFileSync(path.join(signing, 'author.key'), privateKey.export({ type: 'pkcs8', format: 'pem' }));
fs.writeFileSync(crt, cert.toString() + ca.toString());
console.log(`Issued ${cert.subject}, ${cert.validFrom} to ${cert.validTo}`);
