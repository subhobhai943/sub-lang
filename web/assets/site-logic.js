/* SUB Language Website — Pure, testable logic module.
   Works directly in the browser (window.SUBSiteLogic) and in Node.js (module.exports)
   with zero build step required. */
(function (root, factory) {
  if (typeof module === "object" && module.exports) {
    module.exports = factory();
  } else {
    root.SUBSiteLogic = factory();
  }
})(typeof globalThis !== "undefined" ? globalThis : this, function () {
  "use strict";

  var KEYWORDS_SB = [
    "var", "const", "let", "function", "fn", "def", "return", "if", "elif",
    "else", "for", "while", "do", "end", "break", "continue", "try", "catch",
    "finally", "throw", "why", "tx", "import", "ffi", "ui", "class", "extends",
    "implements", "new", "this", "super", "static", "private", "public",
    "protected", "async", "await", "yield", "in", "int", "float", "string",
    "bool", "auto", "void", "ptr", "true", "false", "null", "nil"
  ];
  var CONTEXTUAL_SB = ["switch", "case", "default", "match", "library", "from"];
  var BUILTINS_SB = [
    "print", "show", "println", "input", "str", "to_string", "type", "len",
    "range", "abs", "sqrt", "min", "max", "floor", "ceil", "round", "push",
    "pop", "upper", "lower", "trim", "substring", "char_at", "contains",
    "replace", "split", "join", "tcp_listen", "tcp_accept", "tcp_port",
    "tcp_close", "tls_listen", "http_read_request", "http_respond",
    "http_respond_json", "db_open", "db_exec", "db_query", "db_close",
    "net_fetch", "net_post", "time_ms", "sleep_ms", "ffi_open", "ffi_sym",
    "ffi_call_int", "ffi_close", "read_file", "write_file", "mkdir", "list_dir"
  ];

  var KEYWORDS_EXT = {
    rust: ["fn", "let", "mut", "pub", "struct", "impl", "match", "if", "else", "for", "in", "while", "return", "use", "i64", "f64", "bool", "str", "String", "Vec", "true", "false"],
    c: ["int", "long", "double", "char", "void", "const", "static", "struct", "typedef", "return", "if", "else", "for", "while", "switch", "case", "default", "break", "sizeof", "include"],
    python: ["def", "class", "return", "if", "elif", "else", "for", "in", "while", "import", "from", "as", "try", "except", "finally", "with", "True", "False", "None", "and", "or", "not", "match", "case"],
    go: ["package", "import", "func", "type", "struct", "var", "const", "return", "if", "else", "for", "range", "switch", "case", "default", "int64", "float64", "string", "bool", "true", "false", "nil"]
  };

  var kwRe = new RegExp("^(?:" + KEYWORDS_SB.join("|") + ")$");
  var ctxRe = new RegExp("^(?:" + CONTEXTUAL_SB.join("|") + ")$");
  var bRe = new RegExp("^(?:" + BUILTINS_SB.join("|") + ")$");

  function escHtml(s) {
    return String(s)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function isWordChar(c) {
    return /[A-Za-z0-9_]/.test(c);
  }

  function highlightSB(src) {
    var text = String(src || "");
    var out = [];
    var i = 0;
    var n = text.length;
    while (i < n) {
      var c = text[i];
      if (c === "#" || (c === "/" && text[i + 1] === "/")) {
        var comStart = i;
        while (i < n && text[i] !== "\n") i++;
        out.push('<span class="tok-com">' + escHtml(text.slice(comStart, i)) + "</span>");
        continue;
      }
      if (c === '"') {
        var sStart = i;
        i++;
        while (i < n && text[i] !== '"' && text[i] !== "\n") {
          if (text[i] === "\\") i++;
          i++;
        }
        if (i < n && text[i] === '"') i++;
        out.push('<span class="tok-str">' + escHtml(text.slice(sStart, i)) + "</span>");
        continue;
      }
      if (/[0-9]/.test(c) || (c === "." && /[0-9]/.test(text[i + 1] || ""))) {
        var nStart = i;
        while (i < n && /[0-9._]/.test(text[i])) i++;
        out.push('<span class="tok-num">' + escHtml(text.slice(nStart, i)) + "</span>");
        continue;
      }
      if (/[A-Za-z_]/.test(c)) {
        var wStart = i;
        while (i < n && isWordChar(text[i])) i++;
        var w = text.slice(wStart, i);
        if (kwRe.test(w) || ctxRe.test(w)) {
          out.push('<span class="tok-kw">' + escHtml(w) + "</span>");
        } else if (bRe.test(w) || text[i] === "(") {
          out.push('<span class="tok-fn">' + escHtml(w) + "</span>");
        } else if (/^[A-Z][A-Za-z0-9_]*$/.test(w)) {
          out.push('<span class="tok-type">' + escHtml(w) + "</span>");
        } else {
          out.push(escHtml(w));
        }
        continue;
      }
      out.push(escHtml(c));
      i++;
    }
    return out.join("");
  }

  function highlightTarget(src, lang) {
    if (!lang || lang === "sb" || lang === "sub") return highlightSB(src);
    if (lang === "sh" || lang === "bash" || lang === "shell") return highlightSH(src);
    var kwList = KEYWORDS_EXT[lang] || [];
    var extKwRe = kwList.length ? new RegExp("^(?:" + kwList.join("|") + ")$") : null;
    var text = String(src || "");
    var out = [];
    var i = 0;
    var n = text.length;
    while (i < n) {
      var c = text[i];
      if ((c === "/" && text[i + 1] === "/") || (lang === "python" && c === "#")) {
        var comStart = i;
        while (i < n && text[i] !== "\n") i++;
        out.push('<span class="tok-com">' + escHtml(text.slice(comStart, i)) + "</span>");
        continue;
      }
      if (lang === "c" && c === "#") {
        var ppStart = i;
        while (i < n && text[i] !== "\n") i++;
        out.push('<span class="tok-kw">' + escHtml(text.slice(ppStart, i)) + "</span>");
        continue;
      }
      if (c === '"') {
        var sStart = i;
        i++;
        while (i < n && text[i] !== '"' && text[i] !== "\n") {
          if (text[i] === "\\") i++;
          i++;
        }
        if (i < n && text[i] === '"') i++;
        out.push('<span class="tok-str">' + escHtml(text.slice(sStart, i)) + "</span>");
        continue;
      }
      if (/[0-9]/.test(c)) {
        var nStart = i;
        while (i < n && /[0-9._]/.test(text[i])) i++;
        out.push('<span class="tok-num">' + escHtml(text.slice(nStart, i)) + "</span>");
        continue;
      }
      if (/[A-Za-z_]/.test(c)) {
        var wStart = i;
        while (i < n && isWordChar(text[i])) i++;
        var w = text.slice(wStart, i);
        if (extKwRe && extKwRe.test(w)) {
          out.push('<span class="tok-kw">' + escHtml(w) + "</span>");
        } else if (text[i] === "(" || text[i] === "!") {
          out.push('<span class="tok-fn">' + escHtml(w) + "</span>");
        } else {
          out.push(escHtml(w));
        }
        continue;
      }
      out.push(escHtml(c));
      i++;
    }
    return out.join("");
  }

  function highlightSH(src) {
    return String(src || "").split("\n").map(function (line) {
      var trimmed = line.trim();
      if (trimmed.indexOf("#") === 0) {
        return '<span class="tok-com">' + escHtml(line) + "</span>";
      }
      if (trimmed.indexOf("$ ") === 0 || trimmed.indexOf("> ") === 0 || trimmed.indexOf("PS> ") === 0) {
        var idx = line.indexOf("#");
        if (idx > 0 && line[idx - 1] === " ") {
          return '<span class="tok-shell">' + escHtml(line.slice(0, idx)) + '</span><span class="tok-com">' + escHtml(line.slice(idx)) + "</span>";
        }
        return '<span class="tok-shell">' + escHtml(line) + "</span>";
      }
      return '<span class="t-out">' + escHtml(line) + "</span>";
    }).join("\n");
  }

  function detectOS(userAgent, platform) {
    var ua = String(userAgent || "") + " " + String(platform || "");
    if (/Win(dows|32|64)/i.test(ua) || /WinNT/i.test(ua)) return "windows";
    if (/Mac(intosh|Intel|PPC|OS|68K)/i.test(ua) && !/iPhone|iPad|iPod/i.test(ua)) return "macos";
    if (/FreeBSD|OpenBSD|NetBSD|DragonFly|BSD/i.test(ua)) return "freebsd";
    if (/Linux|X11/i.test(ua)) return "linux";
    return null;
  }

  var RELEASE_PATTERNS = {
    windows: [/windows.*x86_64\.msi$/i],
    macos: [/macos-arm64\.pkg$/i, /sub-macos-arm64\.tar\.gz$/i],
    linux: [/_amd64\.deb$/i, /_arm64\.deb$/i, /-1\.x86_64\.rpm$/i, /-1\.aarch64\.rpm$/i, /sub-linux-x86_64\.tar\.gz$/i, /sub-linux-arm64\.tar\.gz$/i],
    freebsd: [/sub-lang-.*-amd64\.pkg$/i, /sub-freebsd-x86_64\.tar\.gz$/i]
  };

  function matchReleaseAssets(assetNames, patternsByPlatform, repo, tagName) {
    var names = Array.isArray(assetNames) ? assetNames : [];
    var pats = patternsByPlatform || RELEASE_PATTERNS;
    var base = "https://github.com/" + repo + "/releases/download/" + tagName + "/";
    var resolved = {};
    Object.keys(pats).forEach(function (platform) {
      resolved[platform] = pats[platform].map(function (re) {
        var hit = names.find(function (n) { return re.test(n); });
        return hit ? base + hit.replace(/ /g, "%20") : null;
      });
    });
    return resolved;
  }

  var TARGET_CATALOG = [
    { id: "x86_64-linux", name: "Linux x86-64", category: "native", kind: "Direct ELF64", command: "subc app.sb --target x86_64-linux -o app" },
    { id: "aarch64-linux", name: "Linux ARM64", category: "native", kind: "Direct ELF64", command: "subc app.sb --target aarch64-linux -o app" },
    { id: "arm32-linux", name: "Linux ARM32", category: "native", kind: "Direct ELF32", command: "subc app.sb --target arm32-linux -o app" },
    { id: "riscv64-linux", name: "Linux RISC-V 64", category: "native", kind: "Direct ELF64", command: "subc app.sb --target riscv64-linux -o app" },
    { id: "riscv32-linux", name: "Linux RISC-V 32", category: "native", kind: "Direct ELF32", command: "subc app.sb --target riscv32-linux -o app" },
    { id: "x86-linux", name: "Linux x86 (32-bit)", category: "native", kind: "Direct ELF32", command: "subc app.sb --target x86-linux -o app" },
    { id: "x64-windows", name: "Windows x86-64", category: "native", kind: "Direct PE32+ / C", command: "subc app.sb --target x64-windows -o app.exe" },
    { id: "macos-freebsd", name: "macOS & FreeBSD", category: "native", kind: "Native C Backend", command: "subc --via-c app.sb -o app" },
    { id: "python", name: "Python", category: "verified", kind: "CI-Verified", command: "sub app.sb python" },
    { id: "javascript", name: "JavaScript", category: "verified", kind: "CI-Verified", command: "sub app.sb javascript" },
    { id: "typescript", name: "TypeScript", category: "verified", kind: "CI-Verified", command: "sub app.sb typescript" },
    { id: "c", name: "C", category: "verified", kind: "CI-Verified", command: "sub app.sb c" },
    { id: "cpp", name: "C++", category: "verified", kind: "CI-Verified", command: "sub app.sb cpp" },
    { id: "rust", name: "Rust", category: "verified", kind: "CI-Verified", command: "sub app.sb rust" },
    { id: "go", name: "Go", category: "verified", kind: "CI-Verified", command: "sub app.sb go" },
    { id: "java", name: "Java", category: "verified", kind: "CI-Verified", command: "sub app.sb java" },
    { id: "kotlin", name: "Kotlin", category: "verified", kind: "CI-Verified", command: "sub app.sb kotlin" },
    { id: "swift", name: "Swift", category: "verified", kind: "CI-Verified", command: "sub app.sb swift" },
    { id: "ruby", name: "Ruby", category: "verified", kind: "CI-Verified", command: "sub app.sb ruby" },
    { id: "assembly", name: "x86-64 Assembly", category: "generated", kind: "Codegen", command: "sub app.sb assembly" },
    { id: "css", name: "CSS", category: "generated", kind: "UI Stylesheet", command: "sub app.sb css" }
  ];

  function filterTargets(targets, category) {
    var list = Array.isArray(targets) ? targets : TARGET_CATALOG;
    if (!category || category === "all") return list.slice();
    return list.filter(function (item) {
      return item.category === category;
    });
  }

  return {
    escHtml: escHtml,
    highlightSB: highlightSB,
    highlightSH: highlightSH,
    highlightTarget: highlightTarget,
    detectOS: detectOS,
    RELEASE_PATTERNS: RELEASE_PATTERNS,
    matchReleaseAssets: matchReleaseAssets,
    TARGET_CATALOG: TARGET_CATALOG,
    filterTargets: filterTargets
  };
});
