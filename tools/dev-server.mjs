import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const WEB_ROOT = path.resolve(__dirname, '..', 'web');
const PORT = Number(process.env.PORT) || 3000;
const HOST = process.env.HOST || '0.0.0.0';

const MIME_TYPES = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.mjs': 'text/javascript; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.webp': 'image/webp',
  '.ico': 'image/x-icon',
  '.xml': 'application/xml; charset=utf-8',
  '.txt': 'text/plain; charset=utf-8',
  '.woff2': 'font/woff2',
  '.woff': 'font/woff',
  '.sb': 'text/plain; charset=utf-8',
};

function sendError(res, status, message) {
  res.writeHead(status, { 'Content-Type': 'text/plain; charset=utf-8' });
  res.end(message);
}

const server = http.createServer((req, res) => {
  if (req.method !== 'GET' && req.method !== 'HEAD') {
    sendError(res, 405, 'Method Not Allowed');
    return;
  }

  let urlPath = '/';
  try {
    const parsed = new URL(req.url || '/', `http://${req.headers.host || 'localhost'}`);
    urlPath = decodeURIComponent(parsed.pathname);
  } catch {
    sendError(res, 400, 'Bad Request');
    return;
  }

  const normalized = path.posix.normalize(urlPath);
  const relPath = normalized.replace(/^\/+/, '');
  let targetPath = path.resolve(WEB_ROOT, relPath);

  if (targetPath !== WEB_ROOT && !targetPath.startsWith(WEB_ROOT + path.sep)) {
    sendError(res, 403, 'Forbidden');
    return;
  }

  let stat;
  try {
    stat = fs.statSync(targetPath);
  } catch {
    if (!path.extname(targetPath)) {
      const htmlPath = `${targetPath}.html`;
      try {
        stat = fs.statSync(htmlPath);
        targetPath = htmlPath;
      } catch {
        sendError(res, 404, 'Not Found');
        return;
      }
    } else {
      sendError(res, 404, 'Not Found');
      return;
    }
  }

  if (stat.isDirectory()) {
    if (!urlPath.endsWith('/')) {
      res.writeHead(301, { Location: `${urlPath}/` });
      res.end();
      return;
    }
    targetPath = path.join(targetPath, 'index.html');
    try {
      stat = fs.statSync(targetPath);
    } catch {
      sendError(res, 404, 'Not Found');
      return;
    }
  }

  const ext = path.extname(targetPath).toLowerCase();
  const contentType = MIME_TYPES[ext] || 'application/octet-stream';

  res.writeHead(200, {
    'Content-Type': contentType,
    'Content-Length': stat.size,
    'Cache-Control': 'no-cache',
  });

  if (req.method === 'HEAD') {
    res.end();
    return;
  }

  const stream = fs.createReadStream(targetPath);
  stream.on('error', () => {
    if (!res.headersSent) {
      sendError(res, 500, 'Internal Server Error');
    } else {
      res.destroy();
    }
  });
  stream.pipe(res);
});

server.listen(PORT, HOST, () => {
  console.log(`SUB dev server listening on http://${HOST}:${PORT}`);
});
