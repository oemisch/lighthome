// Test-only loopback time authority. One independent, ephemeral PSK on stdin.
import tls from 'node:tls'
import { readFileSync } from 'node:fs'

const key = readFileSync(0)
if (key.length !== 32) throw new Error('Invalid lab clock key')
const server = tls.createServer({
    minVersion: 'TLSv1.2', maxVersion: 'TLSv1.2',
    ciphers: 'PSK-AES128-GCM-SHA256', handshakeTimeout: 2500,
    pskCallback: (_, identity) => identity === 'lh-lab-time-v1' ? key : null
}, socket => {
    const time = Buffer.alloc(8)
    time.writeBigUInt64BE(BigInt(Math.floor(Date.now() / 1000)))
    socket.on('error', () => {})
    socket.end(time)
})
server.listen(0, '127.0.0.1', () => console.log(server.address().port))
process.on('SIGTERM', () => server.close())
