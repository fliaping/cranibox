// Only the signing job receives the private key. Verification runs offline.
import { createPrivateKey, createPublicKey, sign, verify } from 'node:crypto';
import { readFileSync } from 'node:fs';

const keys = JSON.parse(readFileSync(new URL('../../crates/workspace-node/src/update/release-keys.json', import.meta.url)));
const command = process.argv[2];
const input = readFileSync(0, 'utf8');
let envelope;
if (command === 'sign') {
  const key = createPrivateKey(process.env.CRANIBOX_RELEASE_SIGNING_KEY);
  if (key.asymmetricKeyType !== 'ed25519') throw Error('Expected an Ed25519 release key');
  envelope = { manifest: input, signature: sign(null, Buffer.from(input), key).toString('base64') };
} else if (command === 'verify') {
  envelope = JSON.parse(input);
} else {
  throw Error('Expected sign or verify');
}
const message = Buffer.from(envelope.manifest);
const signature = Buffer.from(envelope.signature, 'base64');
const valid = keys.distribution.some((pub) => {
  const x = Buffer.from(pub, 'base64').toString('base64url');
  const key = createPublicKey({ format: 'jwk', key: { kty: 'OKP', crv: 'Ed25519', x } });
  return !keys.peer.includes(pub) && verify(null, message, key, signature);
});
if (!valid) throw Error('Invalid distribution signature or untrusted signing key');
process.stdout.write(command === 'sign' ? JSON.stringify(envelope) : envelope.manifest);
