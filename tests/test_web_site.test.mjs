import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const webDir = path.join(root, "web");

test("required website files exist and are not empty", () => {
  const required = [
    "index.html",
    "changelog.html",
    "security.html",
    "robots.txt",
    "sitemap.xml",
    "CNAME",
    "install.sh",
    "install.ps1",
  ];

  for (const file of required) {
    const filePath = path.join(webDir, file);
    assert.ok(fs.existsSync(filePath), `${file} is missing`);
    assert.ok(fs.statSync(filePath).size > 0, `${file} is empty`);
  }
});

test("HTML internal links and assets resolve", () => {
  const broken = [];

  function visit(dir) {
    for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
      const fullPath = path.join(dir, entry.name);
      if (entry.isDirectory()) {
        visit(fullPath);
      } else if (entry.name.endsWith(".html")) {
        const html = fs.readFileSync(fullPath, "utf8");
        for (const match of html.matchAll(/\b(?:href|src)="([^"]+)"/g)) {
          const target = match[1];
          if (/^(?:https?:|mailto:|#|javascript:|data:)/.test(target)) continue;
          const clean = target.split("#", 1)[0].split("?", 1)[0];
          if (!clean) continue;
          const resolved = clean.startsWith("/")
            ? path.join(webDir, clean.slice(1))
            : path.resolve(dir, clean);
          if (!fs.existsSync(resolved)) broken.push(`${fullPath}: ${target}`);
        }
      }
    }
  }

  visit(webDir);
  assert.deepEqual(broken, []);
});
