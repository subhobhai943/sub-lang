import express from 'express';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const WEB_DIR = path.join(__dirname, 'web');

export function createApp() {
  const app = express();

  app.get('/favicon.ico', (_req, res) => {
    res.redirect(302, '/assets/favicon.svg');
  });

  app.use(
    express.static(WEB_DIR, {
      extensions: ['html'],
      index: 'index.html',
    })
  );

  app.use((_req, res) => {
    res
      .status(404)
      .type('html')
      .send(
        '<!DOCTYPE html><html lang="en"><head><meta charset="UTF-8"><title>404 — SUB Language</title><link rel="stylesheet" href="/assets/style.css"></head><body style="padding:3rem;text-align:center"><h1>404 — Page Not Found</h1><p><a href="/">Return to SUB Language home</a></p></body></html>'
      );
  });

  return app;
}

const isMain =
  process.argv[1] && path.resolve(process.argv[1]) === __filename;

if (isMain) {
  const PORT = Number(process.env.PORT) || 3000;
  const app = createApp();
  app.listen(PORT, '0.0.0.0', () => {
    console.log(`SUB website listening on http://0.0.0.0:${PORT}`);
  });
}
