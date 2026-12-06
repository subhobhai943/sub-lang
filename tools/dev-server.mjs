import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const WEB_ROOT = path.resolve(__dirname, '..', 'web');
const PORT = Number(process.env.PORT) || 3000;

const MIME_TYPES = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
  '.mjs': 'application/javascript; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.webp': 'image/webp',
  '.ico': 'image/x-icon',
  '.txt': 'text/plain; charset=utf-8',
  '.xml': 'application/xml; charset=utf-8',
  '.woff2': 'font/woff2',
};

function resolveFile(urlPathname) {
  let decoded;
  try {
    decoded = decodeURIComponent(urlPathname);
  } catch {
    return { status: 400 };
  }

  const relative = decoded.replace(/^\/+/, '');
  const candidate = path.resolve(WEB_ROOT, relative);

  if (candidate !== WEB_ROOT && !candidate.startsWith(WEB_ROOT + path.sep)) {
    return { status: 403 };
  }

  let stat;
  try {
    stat = fs.statSync(candidate);
  } catch {
    return { status: 404 };
  }

  if (stat.isDirectory()) {
    if (!urlPathname.endsWith('/')) {
      return { status: 301, location: `${urlPathname}/` };
    }
    const indexPath = path.join(candidate, 'index.html');
    try {
      const idxStat = fs.statSync(indexPath);
      if (idxStat.isFile()) return { status: 200, filePath: indexPath };
    } catch {
      return { status: 404 };
    }
    return { status: 404 };
  }

  if (stat.isFile()) {
    return { status: 200, filePath: candidate };
  }

  return { status: 404 };
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
  const result = resolveFile(url.pathname);

  if (result.status === 301) {
    res.writeHead(301, { Location: result.location });
    res.end();
    return;
  }

  if (result.status !== 200) {
    res.writeHead(result.status, { 'Content-Type': 'text/plain; charset=utf-8' });
    res.end(result.status === 404 ? 'Not Found' : 'Bad Request');
    return;
  }

  const ext = path.extname(result.filePath).toLowerCase();
  const contentType = MIME_TYPES[ext] || 'application/octet-stream';
  res.writeHead(200, { 'Content-Type': contentType, 'Cache-Control': 'no-cache' });

  if (req.method === 'HEAD') {
    res.end();
    return;
  }

  const stream = fs.createReadStream(result.filePath);
  stream.on('error', () => {
    if (!res.headersSent) {
      res.writeHead(500, { 'Content-Type': 'text/plain; charset=utf-8' });
    }
    res.end('Internal Server Error');
  });
  stream.pipe(res);
});

server.listen(PORT, '0.0.0.0', () => {
  console.log(`SUB Language site running at http://localhost:${PORT}`);
});
