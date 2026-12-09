import { createHash, randomBytes } from 'node:crypto';
import fs, { readFileSync } from 'node:fs';
import http from 'node:http';
import https from 'node:https';
import zlib from 'node:zlib';
import net from 'node:net';
import path from 'node:path';
import { readFile } from 'node:fs/promises';
import { execFile, spawn } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { root, verifyReference } from './verify.mjs';
import { adaptClient } from './adapt.mjs';
import { discoveryResponse } from './discovery.mjs';
import { createNetworkFixture } from '../../tests/browser/network-fixture.mjs';

const LOCAL_DIR = path.join(root, 'data/local');
const PENDING_NAMES = path.join(LOCAL_DIR, 'pending-names.txt');
const ACCOUNTS = path.join(LOCAL_DIR, 'accounts.json');

function readAccounts() {
  try {
    return JSON.parse(fs.readFileSync(ACCOUNTS, 'utf8'));
  } catch {
    return {};
  }
}

function saveAccounts(data) {
  fs.mkdirSync(path.dirname(ACCOUNTS), { recursive: true });
  fs.writeFileSync(ACCOUNTS, `${JSON.stringify(data, null, 2)}\n`);
}

function hashPassword(password, salt) {
  return createHash('sha256').update(`${salt}:${password}`).digest('hex');
}

function queueName(token, name) {
  fs.mkdirSync(path.dirname(PENDING_NAMES), { recursive: true });
  fs.appendFileSync(PENDING_NAMES, `${token}\t${name}\n`);
}

const OWNERS = path.join(root, 'data/local/name-owners.txt');

// 名字还没有归属账号时，重新排进队列，让 world_host 认领
function requeueName(token, name) {
  try {
    const owners = fs.existsSync(OWNERS) ? fs.readFileSync(OWNERS, 'utf8') : '';
    const bound = owners
      .split(/\r?\n/)
      .some((line) => line.split('\t')[0] === name);
    if (bound) return;
    const pending = fs.existsSync(PENDING_NAMES) ? fs.readFileSync(PENDING_NAMES, 'utf8') : '';
    const already = pending
      .split(/\r?\n/)
      .some((line) => line.split('\t')[1] === name);
    if (already) return;
    fs.appendFileSync(PENDING_NAMES, `${token}\t${name}\n`);
  } catch {
    /* ignore */
  }
}

function registerGuest(name, password, done) {
  if (!/^[A-Za-z0-9_-]{3,13}$/.test(name) || /[-_]{2}/.test(name) || password.length < 4) {
    done({ ok: false, error: 'invalid' });
    return;
  }
  const accounts = readAccounts();
  const key = name.toLowerCase();
  if (accounts[key]) {
    done({ ok: false, error: 'taken' });
    return;
  }
  const salt = randomBytes(16).toString('hex');
  const token = randomBytes(32).toString('hex');
  accounts[key] = { name, salt, hash: hashPassword(password, salt), token, created: Date.now() };
  try {
    saveAccounts(accounts);
    queueName(token, name);
    requeueName(token, name);
    done({ ok: true, token, name });
  } catch {
    done({ ok: false, error: 'store' });
  }
}

function loginGuest(name, password, done) {
  const accounts = readAccounts();
  const entry = accounts[String(name).toLowerCase()];
  if (!entry) {
    done({ ok: false, error: 'nouser' });
    return;
  }
  if (hashPassword(password, entry.salt) !== entry.hash) {
    done({ ok: false, error: 'badpass' });
    return;
  }
  requeueName(entry.token, entry.name);
  done({ ok: true, token: entry.token, name: entry.name });
}

const compressedCache = new Map();

export async function startWorldHost({
  port = 0,
  staticOnly = false,
  nativeBinary = path.join(root, 'build/world/native/world_host'),
  database = path.join(root, 'data/local/guests.sqlite'),
  discovery = 'normal',
  transport,
  origin,
  hostAddress = '127.0.0.1',
} = {}) {
  if (!Number.isInteger(port) || port < 0 || port > 65535) throw new Error('Invalid World port');
  if (!['normal', 'offline', 'empty'].includes(discovery))
    throw new Error('Invalid discovery fixture');
  const manifest = await verifyReference();
  const resources = new Map(manifest.files.filter((f) => f.serveAt).map((f) => [f.serveAt, f]));
  resources.set('/', { path: 'web/index.html', contentType: 'text/html; charset=utf-8' });
  resources.set('/local.js', {
    path: 'web/local.js',
    contentType: 'text/javascript; charset=utf-8',
  });
  resources.set('/local-gate.js', {
    path: 'web/local-gate.js',
    contentType: 'text/javascript; charset=utf-8',
  });
  const adaptedRaw = staticOnly ? null : adaptClient();
  // Public-hosting fix: the frozen client refuses to run unless the page hostname
  // is exactly "localhost". Keep that bridge answer stable on any public origin.
  const adapted = adaptedRaw && {
    ...adaptedRaw,
    source: adaptedRaw.source
      .replace(/R\(location\.hostname\)/g, 'R("localhost")')
      // Site-key gate: the frozen client answers its site key with the bare page
      // hostname unless it is florr.io, and only initialises when the answer is
      // exactly "localhost". Pin that bridge too, so a bare-IP origin boots.
      .replace(
        /\b\d{6,8}:\(\)=>\{var a=location\.hostname;if\("florr\.io"==a\|\|a\.endsWith\("\.florr\.io"\)\)a="florr\.io";return R\(a\)\}/g,
        (match) => `${match.split(':')[0]}:()=>"localhost"`,
      ),
  };
  const networkFixture = transport === undefined ? null : createNetworkFixture(transport);
  const csp =
    "default-src 'self'; script-src 'self' 'unsafe-inline' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; font-src 'self'; connect-src 'self'; frame-src 'none'; object-src 'none'; base-uri 'self'";
  let backendPort, child;
  const sockets = new Set();
  const upstreamSockets = new Set();
  const requestHandler = async (request, response) => {
    let route;
    try {
      route = new URL(request.url, 'http://localhost').pathname;
    } catch {
      response.writeHead(400).end();
      return;
    }
    if (route === '/local/claim') {
      const claimed = String(new URL(request.url, 'http://localhost').searchParams.get('name') || '').trim();
      if (!/^[A-Za-z0-9_-]{3,13}$/.test(claimed)) {
        response.writeHead(400, { 'Content-Type': 'application/json' }).end(JSON.stringify({ ok: false }));
        return;
      }
      try {
        fs.writeFileSync(path.join(root, 'data/local/claim-next.txt'), claimed + '\n');
      } catch {
        /* ignore */
      }
      response.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' })
        .end(JSON.stringify({ ok: true }));
      return;
    }
    if (route === '/local/register' || route === '/local/login') {
      const query = new URL(request.url, 'http://localhost').searchParams;
      const name = String(query.get('name') || '').trim();
      const password = String(query.get('password') || '');
      const handler = route === '/local/register' ? registerGuest : loginGuest;
      handler(name, password, (result) => {
        response
          .writeHead(result.ok ? 200 : 409, {
            'Content-Type': 'application/json',
            'Cache-Control': 'no-store',
          })
          .end(JSON.stringify(result));
      });
      return;
    }
    const testPost =
      !staticOnly &&
      request.method === 'POST' &&
      [
        '/world/test/disconnect',
        '/world/test/notice',
        '/world/test/projection',
        '/world/test/transfer',
        '/world/test/fixture',
        '/world/test/kill',
        '/world/test/respawn',
        '/world/test/clock',
        '/world/test/saturate',
      ].includes(route);
    if (!['GET', 'HEAD'].includes(request.method) && !testPost) {
      response.writeHead(405).end();
      return;
    }
    const found = staticOnly ? null : discoveryResponse(route);
    if (found) {
      response.writeHead(discovery === 'offline' ? 503 : found.status, {
        'Content-Type': 'application/json',
        'Cache-Control': 'no-store',
      });
      response.end(
        request.method === 'HEAD'
          ? undefined
          : JSON.stringify(discovery === 'empty' ? { servers: {} } : found.body),
      );
      return;
    }
    if (!staticOnly && route.startsWith('/world/')) {
      if (!backendPort) {
        response.writeHead(503).end('Local backend unavailable');
        return;
      }
      const upstream = http.request(
        {
          hostname: '127.0.0.1',
          port: backendPort,
          path: request.url,
          method: request.method,
          headers: request.headers,
        },
        (incoming) => {
          response.writeHead(incoming.statusCode, incoming.headers);
          incoming.pipe(response);
        },
      );
      upstream.on('error', () => {
        if (!response.headersSent) response.writeHead(503);
        response.end();
      });
      upstream.setTimeout(10000, () => upstream.destroy(new Error('Local backend timeout')));
      request.on('aborted', () => upstream.destroy());
      response.on('close', () => {
        if (!response.writableFinished) upstream.destroy();
      });
      request.pipe(upstream);
      return;
    }
    const resource = resources.get(route);
    if (!resource) {
      response.writeHead(404).end('Unknown local resource');
      return;
    }
    try {
      let body =
        route === '/client.js' && adapted
          ? Buffer.from(adapted.source)
          : await readFile(path.join(root, resource.path));
      if (route === '/' && adapted)
        body = Buffer.from(
          body
            .toString()
            .replace(
              '<script src="/client.js">',
              '<script src="/local.js"></script>\n  <script src="/local-gate.js"></script>\n  <script src="/client.js">',
            ),
        );
      // 静态资源压缩 + 长缓存：client.wasm 单文件 9.8MB，之前每次刷新都重下
      const accept = String(request.headers['accept-encoding'] || '');
      const cacheable = route !== '/' && !route.startsWith('/local');
      let payload = body;
      let encoding = 'identity';
      if (cacheable && body.length > 1024) {
        const useBrotli = /\bbr\b/.test(accept);
        const useGzip = /\bgzip\b/.test(accept);
        if (useBrotli || useGzip) {
          const key = `${route}:${useBrotli ? 'br' : 'gzip'}`;
          let cached = compressedCache.get(key);
          if (!cached) {
            cached = useBrotli
              ? zlib.brotliCompressSync(body, {
                  params: { [zlib.constants.BROTLI_PARAM_QUALITY]: 5 },
                })
              : zlib.gzipSync(body);
            compressedCache.set(key, cached);
          }
          payload = cached;
          encoding = useBrotli ? 'br' : 'gzip';
        }
      }
      const headers = {
        'Content-Type': resource.contentType,
        'Content-Length': payload.length,
        'Cache-Control': cacheable ? 'public, max-age=31536000, immutable' : 'no-store',
        'Content-Security-Policy': csp,
        'X-Content-Type-Options': 'nosniff',
        Vary: 'Accept-Encoding',
      };
      if (encoding !== 'identity') headers['Content-Encoding'] = encoding;
      response.writeHead(200, headers);
      response.end(request.method === 'HEAD' ? undefined : payload);
    } catch {
      response.writeHead(500).end('Missing preview resource');
    }
  };

  const server = http.createServer(requestHandler);
  server.on('connection', (socket) => {
    sockets.add(socket);
    socket.on('close', () => sockets.delete(socket));
  });
  const upgradeHandler = (request, socket, head) => {
    const fail = (status) =>
      socket.end(`HTTP/1.1 ${status}\r\nConnection: close\r\nContent-Length: 0\r\n\r\n`);
    if (!backendPort) {
      fail('503 Service Unavailable');
      return;
    }
    if (!['/world/socket/world-map-0', '/world/socket/world-latency'].includes(request.url)) {
      fail('404 Not Found');
      return;
    }
    if (request.headers.origin !== publicOrigin) {
      fail('403 Forbidden');
      return;
    }
    socket.pause();
    const upstream = net.connect(backendPort, '127.0.0.1', () => {
      let handshake = `${request.method} ${request.url} HTTP/${request.httpVersion}\r\n`;
      for (let i = 0; i < request.rawHeaders.length; i += 2)
        handshake += `${request.rawHeaders[i]}: ${request.rawHeaders[i + 1]}\r\n`;
      upstream.write(handshake + '\r\n');
      if (networkFixture) networkFixture.pipe(socket, upstream, head);
      else {
        if (head.length) upstream.write(head);
        socket.pipe(upstream).pipe(socket);
      }
      socket.resume();
    });
    upstreamSockets.add(upstream);
    upstream.on('close', () => {
      upstreamSockets.delete(upstream);
      socket.destroy();
    });
    upstream.on('error', () => socket.destroy());
    socket.on('error', () => upstream.destroy());
    socket.on('close', () => upstream.destroy());
  };

  server.on('upgrade', upgradeHandler);
  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(port, hostAddress, resolve);
  });

  // Inline TLS: 玩家直接连这里，省掉 tlsfront 那一跳
  let tlsServer = null;
  let tlsCertPath = null;
  const httpsPort = Number(process.env.WORLD_HTTPS_PORT || 0);
  if (httpsPort > 0) {
    const certDir =
      process.env.TLS_CERT_DIR || path.join(process.env.HOME || '.', 'florrio-tls', 'certs-ip');
    tlsCertPath = path.join(certDir, 'fullchain.pem');
    const readCert = () => ({
      cert: readFileSync(tlsCertPath),
      key: readFileSync(path.join(certDir, 'key.pem')),
    });
    tlsServer = https.createServer({ ...readCert(), minVersion: 'TLSv1.2' }, requestHandler);
    tlsServer.on('upgrade', upgradeHandler);
    tlsServer.on('connection', (socket) => {
      sockets.add(socket);
      socket.on('close', () => sockets.delete(socket));
    });
    await new Promise((resolve, reject) => {
      tlsServer.once('error', reject);
      tlsServer.listen(httpsPort, '0.0.0.0', resolve);
    });
    // 证书热加载：续期后无需重启
    setInterval(() => {
      try {
        tlsServer.setSecureContext(readCert());
      } catch {
        /* 保留旧证书 */
      }
    }, 300000).unref();
  }
  const url = `http://localhost:${server.address().port}/`;
  if (!['127.0.0.1', '0.0.0.0'].includes(hostAddress)) throw new Error('Invalid preview bind address');
  if (hostAddress === '0.0.0.0' && !origin) throw new Error('WORLD_PUBLIC_ORIGIN is required for public binding');
  const parsedOrigin = new URL(origin ?? url);
  if (!['http:', 'https:'].includes(parsedOrigin.protocol) || parsedOrigin.username || parsedOrigin.password || parsedOrigin.pathname !== '/' || parsedOrigin.search || parsedOrigin.hash) throw new Error('Invalid public origin');
  const publicOrigin = parsedOrigin.origin;
  let nativeLog = '';
  let closePromise;
  let childExit;
  function close() {
    return (closePromise ??= (async () => {
      backendPort = undefined;
      networkFixture?.close();
      for (const socket of sockets) socket.destroy();
      for (const socket of upstreamSockets) socket.destroy();
      server.closeAllConnections();
      tlsServer?.closeAllConnections();
      await new Promise((resolve) => server.close(resolve));
      if (tlsServer) await new Promise((resolve) => tlsServer.close(resolve));
      if (child && child.exitCode === null && child.signalCode === null && child.pid) {
        child.kill('SIGTERM');
        const killTimeout = setTimeout(() => child.kill('SIGKILL'), 2000);
        try {
          await childExit;
        } finally {
          clearTimeout(killTimeout);
        }
      }
    })());
  }
  try {
    if (!staticOnly) {
      child = spawn(
        nativeBinary,
        ['--port', '0', '--database', database, '--origin', publicOrigin],
        {
          stdio: ['ignore', 'pipe', 'pipe'],
          env: {
            ...process.env,
            // 绝对路径，避免 world_host 的工作目录不同导致读不到名字队列
            WORLD_PENDING_NAMES: path.join(root, 'data/local/pending-names.txt'),
            WORLD_NAME_OWNERS: path.join(root, 'data/local/name-owners.txt'),
          },
        },
      );
      childExit = new Promise((resolve) => {
        child.once('exit', resolve);
        child.once('error', resolve);
      });
      await new Promise((resolve, reject) => {
        const timeout = setTimeout(() => reject(new Error('Native host startup timeout')), 10000);
        const fail = (error) => {
          clearTimeout(timeout);
          reject(error);
        };
        child.once('error', fail);
        let started = false;
        child.once('exit', (code) => {
          backendPort = undefined;
          if (!started) fail(new Error(`Native host exited ${code}: ${nativeLog}`));
        });
        let pending = '';
        const log = (chunk) => {
          nativeLog = (nativeLog + chunk).slice(-1024 * 1024);
        };
        child.stdout.on('data', (chunk) => {
          log(chunk);
          pending += chunk;
          const lines = pending.split('\n');
          pending = lines.pop();
          if (pending.length > 1024 * 1024) {
            fail(new Error('Native host log line too long'));
            return;
          }
          for (const line of lines) {
            try {
              const item = JSON.parse(line);
              if (
                !started &&
                item.event === 'listening' &&
                Number.isInteger(item.port) &&
                item.port > 0 &&
                item.port <= 65535
              ) {
                backendPort = item.port;
                started = true;
                clearTimeout(timeout);
                resolve();
              }
            } catch {
              /* incomplete line */
            }
          }
        });
        child.stderr.on('data', log);
      });
    }
  } catch (error) {
    await close();
    throw error;
  }
  return {
    url,
    origin: publicOrigin,
    manifest,
    adaptation: adapted?.audit,
    transport: networkFixture,
    close,
    get nativeLog() {
      return nativeLog;
    },
  };
}

if (process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  const port = Number(process.env.WORLD_PREVIEW_PORT || 8490);
  if (!Number.isInteger(port) || port < 0 || port > 65535)
    throw new Error('Invalid WORLD_PREVIEW_PORT');
  const host = await startWorldHost({
    port,
    staticOnly: process.argv.includes('--static'),
    origin: process.env.WORLD_PUBLIC_ORIGIN,
    hostAddress: process.env.WORLD_PREVIEW_HOST || '127.0.0.1',
  });
  console.log(`World original client: ${host.origin}/`);
  console.log(
    host.adaptation
      ? `Local C++ backend; runtime JS ${host.adaptation.derived.sha256}`
      : 'Static original-client preview',
  );
  for (const signal of ['SIGINT', 'SIGTERM'])
    process.once(signal, async () => {
      await host.close();
      process.exit(0);
    });
}
