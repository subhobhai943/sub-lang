/* SUB language (.sb) & shell syntax highlighter.
   Delegates to window.SUBSiteLogic when present, with a clean fallback for subpages. */
(function () {
  "use strict";

  function esc(s) {
    return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
  }

  function fallbackSB(src) {
    var kw = /^(?:var|const|let|function|fn|def|return|if|elif|else|for|while|do|end|break|continue|try|catch|finally|throw|why|tx|import|ffi|ui|class|extends|implements|new|this|super|static|private|public|protected|async|await|yield|in|int|float|string|bool|auto|void|ptr|true|false|null|nil|switch|case|default|match)$/;
    var out = [], i = 0, n = src.length;
    while (i < n) {
      var c = src[i];
      if (c === "#" || (c === "/" && src[i + 1] === "/")) {
        var cs = i; while (i < n && src[i] !== "\n") i++;
        out.push('<span class="tok-com">' + esc(src.slice(cs, i)) + "</span>"); continue;
      }
      if (c === '"') {
        var ss = i; i++;
        while (i < n && src[i] !== '"' && src[i] !== "\n") { if (src[i] === "\\") i++; i++; }
        if (i < n && src[i] === '"') i++;
        out.push('<span class="tok-str">' + esc(src.slice(ss, i)) + "</span>"); continue;
      }
      if (/[0-9]/.test(c)) {
        var ns = i; while (i < n && /[0-9._]/.test(src[i])) i++;
        out.push('<span class="tok-num">' + esc(src.slice(ns, i)) + "</span>"); continue;
      }
      if (/[A-Za-z_]/.test(c)) {
        var ws = i; while (i < n && /[A-Za-z0-9_]/.test(src[i])) i++;
        var w = src.slice(ws, i);
        if (kw.test(w)) out.push('<span class="tok-kw">' + esc(w) + "</span>");
        else if (src[i] === "(") out.push('<span class="tok-fn">' + esc(w) + "</span>");
        else out.push(esc(w));
        continue;
      }
      out.push(esc(c)); i++;
    }
    return out.join("");
  }

  function fallbackSH(src) {
    return src.split("\n").map(function (line) {
      if (line.trim().indexOf("$") === 0) return '<span class="tok-shell">' + esc(line) + "</span>";
      return '<span class="t-out">' + esc(line) + "</span>";
    }).join("\n");
  }

  function highlightSB(src) {
    return window.SUBSiteLogic ? window.SUBSiteLogic.highlightSB(src) : fallbackSB(src);
  }

  function highlightSH(src) {
    return window.SUBSiteLogic ? window.SUBSiteLogic.highlightSH(src) : fallbackSH(src);
  }

  function apply() {
    var blocks = document.querySelectorAll("code.lang-sb");
    for (var k = 0; k < blocks.length; k++) {
      if (blocks[k].dataset.highlighted) continue;
      blocks[k].innerHTML = highlightSB(blocks[k].textContent);
      blocks[k].dataset.highlighted = "1";
    }
    var sh = document.querySelectorAll("code.lang-sh");
    for (var j = 0; j < sh.length; j++) {
      if (sh[j].dataset.highlighted) continue;
      sh[j].innerHTML = highlightSH(sh[j].textContent);
      sh[j].dataset.highlighted = "1";
    }
  }

  window.SUBHighlight = { highlightSB: highlightSB, highlightSH: highlightSH, apply: apply };

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", apply);
  } else {
    apply();
  }
})();
