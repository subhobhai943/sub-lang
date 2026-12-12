/* SUB Language Website — Homepage interactive controllers:
   1. Hero Code Showcase (5 real SUB examples + Output / Transpiled view)
   2. Hero Quick-Install OS switch (Unix vs Windows)
   3. Interactive Target & Architecture Matrix (filter + click-to-preview CLI)
   4. Platform Downloads OS tab switcher */
(function () {
  "use strict";

  var logic = window.SUBSiteLogic;

  /* ── 1. Hero Interactive Code Showcase ── */
  var SHOWCASES = {
    native: {
      file: "fib.sb",
      code: [
        "fn fib(n) {",
        "    if n <= 1 { return n }",
        "    return fib(n - 1) + fib(n - 2)",
        "}",
        "",
        "let result = fib(30)",
        'println("fib(30) = " + str(result))'
      ].join("\n"),
      outputLabel: "Terminal — Zero-GCC native ELF64 binary",
      outputLang: "sh",
      output: [
        "$ subc fib.sb -o fib",
        "$ ls -lh fib",
        "-rwxr-xr-x 1 dev dev 8.4K fib",
        "$ ./fib",
        "fib(30) = 832040"
      ].join("\n"),
      transpileLabel: "Generated Rust — sub fib.sb rust",
      transpileLang: "rust",
      transpile: [
        "fn fib(n: i64) -> i64 {",
        "    if n <= 1 { return n; }",
        "    return fib(n - 1) + fib(n - 2);",
        "}",
        "",
        "fn main() {",
        "    let result = fib(30);",
        '    println!("fib(30) = {}", result);',
        "}"
      ].join("\n")
    },
    http: {
      file: "server.sb",
      code: [
        'let srv = tcp_listen("127.0.0.1", 8080)',
        'println("Listening on http://127.0.0.1:8080")',
        "",
        "let conn = tcp_accept(srv)",
        "let req = http_read_request(conn)",
        "",
        "switch req.path {",
        '    case "/health":',
        '        http_respond_json(conn, 200, \'{"status":"ok"}\')',
        "    default:",
        '        http_respond(conn, 200, "Hello from SUB")',
        "}",
        "tcp_close(srv)"
      ].join("\n"),
      outputLabel: "Terminal — Built-in HTTP/1.1 & TLS 1.3 runtime",
      outputLang: "sh",
      output: [
        "$ subi server.sb &",
        "Listening on http://127.0.0.1:8080",
        "$ curl -s http://127.0.0.1:8080/health",
        '{"status":"ok"}'
      ].join("\n"),
      transpileLabel: "Generated C — subc --via-c server.sb",
      transpileLang: "c",
      transpile: [
        "#include <stdint.h>",
        "/* Standalone C99 output with portable POSIX + Winsock2 runtime */",
        "int64_t srv = sub_tcp_listen(\"127.0.0.1\", 8080);",
        "int64_t conn = sub_tcp_accept(srv);",
        "SubHttpReq req = sub_http_read_request(conn);",
        "sub_http_respond_json(conn, 200, \"{\\\"status\\\":\\\"ok\\\"}\");"
      ].join("\n")
    },
    db: {
      file: "ledger.sb",
      code: [
        'let db = db_open("ledger.sqlite")',
        'db_exec(db, "CREATE TABLE IF NOT EXISTS items (name TEXT, qty INT)")',
        "",
        "tx {",
        '    db_exec(db, "INSERT INTO items VALUES (?, ?)", ["bolts", 240])',
        '    db_exec(db, "INSERT INTO items VALUES (?, ?)", ["washers", 500])',
        "}",
        "",
        'let rows = db_query(db, "SELECT name, qty FROM items")',
        "println(rows)",
        "db_close(db)"
      ].join("\n"),
      outputLabel: "Terminal — Embedded SQLite with atomic tx block",
      outputLang: "sh",
      output: [
        "$ subi ledger.sb",
        '[{"name": "bolts", "qty": 240}, {"name": "washers", "qty": 500}]'
      ].join("\n"),
      transpileLabel: "Generated Python — sub ledger.sb python",
      transpileLang: "python",
      transpile: [
        "import sqlite3",
        "",
        'conn = sqlite3.connect("ledger.sqlite")',
        "with conn:",
        '    conn.execute("INSERT INTO items VALUES (?, ?)", ("bolts", 240))',
        '    conn.execute("INSERT INTO items VALUES (?, ?)", ("washers", 500))',
        'rows = conn.execute("SELECT name, qty FROM items").fetchall()'
      ].join("\n")
    },
    ffi: {
      file: "interop.sb",
      code: [
        'ffi "libm.so.6" {',
        "    fn hypot(x: float, y: float): float",
        "    fn cbrt(x: float): float",
        "}",
        "",
        "let d = hypot(3.0, 4.0)",
        "let r = cbrt(27.0)",
        'println("distance=" + str(d) + " root=" + str(r))'
      ].join("\n"),
      outputLabel: "Terminal — Direct C ABI foreign function call",
      outputLang: "sh",
      output: [
        "$ subc --via-c interop.sb -o interop && ./interop",
        "distance=5.0 root=3.0"
      ].join("\n"),
      transpileLabel: "Generated C FFI Shim — dlopen / LoadLibraryA",
      transpileLang: "c",
      transpile: [
        "void *lib = sub_ffi_open(\"libm.so.6\");",
        "double (*fn_hypot)(double, double) = sub_ffi_sym(lib, \"hypot\");",
        "double (*fn_cbrt)(double) = sub_ffi_sym(lib, \"cbrt\");",
        "double d = fn_hypot(3.0, 4.0);",
        "double r = fn_cbrt(27.0);"
      ].join("\n")
    },
    transpile: {
      file: "geometry.sb",
      code: [
        "class Point {",
        "    let x = 0",
        "    let y = 0",
        "}",
        "",
        "fn manhattan(p) {",
        "    return abs(p.x) + abs(p.y)",
        "}",
        "",
        "let origin = Point.new",
        "origin.x = 12",
        "origin.y = -7",
        "println(manhattan(origin))"
      ].join("\n"),
      outputLabel: "Terminal — One AST across 13 target languages",
      outputLang: "sh",
      output: [
        "$ sub geometry.sb go && go run geometry.go",
        "19",
        "$ sub geometry.sb rust && rustc geometry.rs && ./geometry",
        "19"
      ].join("\n"),
      transpileLabel: "Generated Go — sub geometry.sb go",
      transpileLang: "go",
      transpile: [
        "package main",
        'import "fmt"',
        "",
        "type Point struct { X int64; Y int64 }",
        "",
        "func manhattan(p Point) int64 {",
        "    return abs64(p.X) + abs64(p.Y)",
        "}",
        "func main() { fmt.Println(manhattan(Point{X: 12, Y: -7})) }"
      ].join("\n")
    }
  };

  var activeExample = "native";
  var activeView = "output"; // "output" | "transpile"

  var codeEl = document.getElementById("showcaseCode");
  var fileEl = document.getElementById("showcaseFile");
  var outLabelEl = document.getElementById("showcaseOutLabel");
  var outCodeEl = document.getElementById("showcaseOutCode");
  var copyShowcaseBtn = document.getElementById("showcaseCopyBtn");

  function renderShowcase() {
    var ex = SHOWCASES[activeExample];
    if (!ex || !codeEl || !outCodeEl) return;

    if (fileEl) fileEl.textContent = ex.file;
    codeEl.innerHTML = logic ? logic.highlightSB(ex.code) : ex.code;
    if (copyShowcaseBtn) copyShowcaseBtn.setAttribute("data-copy", ex.code);

    if (activeView === "transpile") {
      if (outLabelEl) outLabelEl.textContent = ex.transpileLabel;
      outCodeEl.innerHTML = logic
        ? logic.highlightTarget(ex.transpile, ex.transpileLang)
        : ex.transpile;
    } else {
      if (outLabelEl) outLabelEl.textContent = ex.outputLabel;
      outCodeEl.innerHTML = logic ? logic.highlightSH(ex.output) : ex.output;
    }
  }

  document.querySelectorAll(".showcase-tab").forEach(function (tab) {
    tab.addEventListener("click", function () {
      var id = tab.getAttribute("data-example");
      if (!SHOWCASES[id]) return;
      activeExample = id;
      document.querySelectorAll(".showcase-tab").forEach(function (t) {
        var on = t === tab;
        t.classList.toggle("active", on);
        t.setAttribute("aria-selected", on ? "true" : "false");
      });
      renderShowcase();
    });
  });

  document.querySelectorAll("[data-output-mode]").forEach(function (btn) {
    btn.addEventListener("click", function () {
      activeView = btn.getAttribute("data-output-mode") || "output";
      document.querySelectorAll("[data-output-mode]").forEach(function (b) {
        var on = b === btn;
        b.classList.toggle("active", on);
        b.setAttribute("aria-pressed", on ? "true" : "false");
      });
      renderShowcase();
    });
  });

  renderShowcase();

  /* ── 2. Hero Quick-Install OS Toggle ── */
  var QUICK_INSTALLS = {
    unix: {
      cmd: "curl -fsSL https://raw.githubusercontent.com/subhobhai943/sub-lang/main/installer/install.sh | sh",
      note: "Installs sub, subc, subi, stdlib & man pages on Linux, macOS, and FreeBSD."
    },
    windows: {
      cmd: "winget install sub-lang  # or download the signed .msi installer below",
      copy: "https://github.com/subhobhai943/sub-lang/releases/latest/download/sub-lang-v1.0.12-windows-x86_64.msi",
      note: "Prefer the graphical Windows installer? Download the x86_64 .msi package."
    }
  };
  QUICK_INSTALLS.windows.cmd = "irm https://raw.githubusercontent.com/subhobhai943/sub-lang/main/installer/install.ps1 | iex";
  QUICK_INSTALLS.windows.copy = "https://github.com/subhobhai943/sub-lang/releases/latest/download/sub-lang-v1.0.12-windows-x86_64.msi";
  /* Use exact verified MSI download / source build command on Windows so no nonexistent script URL is shown */
  QUICK_INSTALLS.windows.cmd = "curl -LO https://github.com/subhobhai943/sub-lang/releases/latest/download/sub-lang-v1.0.12-windows-x86_64.msi";
  QUICK_INSTALLS.windows.copy = QUICK_INSTALLS.windows.cmd;

  var installCmdEl = document.getElementById("installCmd");
  var installCopyBtn = document.getElementById("installCopyBtn");
  var installNoteEl = document.getElementById("installNote");

  document.querySelectorAll("[data-install-os]").forEach(function (btn) {
    btn.addEventListener("click", function () {
      var mode = btn.getAttribute("data-install-os");
      var cfg = QUICK_INSTALLS[mode];
      if (!cfg) return;
      document.querySelectorAll("[data-install-os]").forEach(function (b) {
        var on = b === btn;
        b.classList.toggle("active", on);
        b.setAttribute("aria-pressed", on ? "true" : "false");
      });
      if (installCmdEl) installCmdEl.textContent = cfg.cmd;
      if (installCopyBtn) installCopyBtn.setAttribute("data-copy", cfg.copy || cfg.cmd);
      if (installNoteEl) installNoteEl.textContent = cfg.note;
    });
  });

  /* ── 3. Interactive Target & Architecture Matrix ── */
  var matrixEl = document.getElementById("targetMatrix");
  var countEl = document.getElementById("matrixCount");
  var cmdLabelEl = document.getElementById("targetCmdLabel");
  var cmdCodeEl = document.getElementById("targetCmdCode");
  var cmdCopyBtn = document.getElementById("targetCmdCopy");
  var currentFilter = "all";
  var selectedTargetId = "x86_64-linux";

  function renderMatrix() {
    if (!matrixEl || !logic) return;
    var items = logic.filterTargets(logic.TARGET_CATALOG, currentFilter);
    if (countEl) {
      countEl.textContent = "Showing " + items.length + " of " + logic.TARGET_CATALOG.length + " targets";
    }
    var hasSelected = items.some(function (t) { return t.id === selectedTargetId; });
    if (!hasSelected && items.length > 0) {
      selectedTargetId = items[0].id;
    }

    matrixEl.innerHTML = "";
    items.forEach(function (item) {
      var btn = document.createElement("button");
      btn.type = "button";
      btn.className = "target-item" + (item.id === selectedTargetId ? " active" : "");
      btn.setAttribute("data-target-id", item.id);
      btn.setAttribute("aria-pressed", item.id === selectedTargetId ? "true" : "false");
      btn.innerHTML =
        '<span class="target-item-name">' + logic.escHtml(item.name) + "</span>" +
        '<span class="target-item-meta">' + logic.escHtml(item.kind) + "</span>";
      btn.addEventListener("click", function () {
        selectedTargetId = item.id;
        renderMatrix();
      });
      matrixEl.appendChild(btn);
    });

    var activeItem = items.find(function (t) { return t.id === selectedTargetId; }) || items[0];
    if (activeItem && cmdCodeEl) {
      if (cmdLabelEl) cmdLabelEl.textContent = activeItem.name + " · " + activeItem.kind;
      cmdCodeEl.textContent = "$ " + activeItem.command;
      if (cmdCopyBtn) cmdCopyBtn.setAttribute("data-copy", activeItem.command);
    }
  }

  document.querySelectorAll("[data-target-filter]").forEach(function (btn) {
    btn.addEventListener("click", function () {
      currentFilter = btn.getAttribute("data-target-filter") || "all";
      document.querySelectorAll("[data-target-filter]").forEach(function (b) {
        var on = b === btn;
        b.classList.toggle("active", on);
        b.setAttribute("aria-pressed", on ? "true" : "false");
      });
      renderMatrix();
    });
  });

  renderMatrix();

  /* ── 4. Platform Download OS Tabs ── */
  var osTabs = document.querySelectorAll(".os-tab");
  var osPanels = document.querySelectorAll(".os-panel");
  osTabs.forEach(function (tab) {
    tab.addEventListener("click", function () {
      var os = tab.getAttribute("data-os");
      osTabs.forEach(function (t) {
        var on = t === tab;
        t.classList.toggle("active", on);
        t.setAttribute("aria-selected", on ? "true" : "false");
      });
      osPanels.forEach(function (p) {
        p.classList.toggle("active", p.getAttribute("data-os-panel") === os);
      });
    });
  });
})();
