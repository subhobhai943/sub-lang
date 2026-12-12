/* SUB Language Website — Shared navigation, copy-to-clipboard, and docs enhancements. */
(function () {
  "use strict";

  /* ── Mobile Navigation Drawer ── */
  var toggle = document.getElementById("navToggle");
  var nav = document.getElementById("siteNav");
  if (toggle && nav) {
    toggle.addEventListener("click", function () {
      var open = nav.classList.toggle("open");
      toggle.setAttribute("aria-expanded", open ? "true" : "false");
    });
    nav.addEventListener("click", function (e) {
      if (e.target.tagName === "A") {
        nav.classList.remove("open");
        toggle.setAttribute("aria-expanded", "false");
      }
    });
    document.addEventListener("keydown", function (e) {
      if (e.key === "Escape" && nav.classList.contains("open")) {
        nav.classList.remove("open");
        toggle.setAttribute("aria-expanded", "false");
        toggle.focus();
      }
    });
  }

  /* ── Docs Mobile Sidebar Toggle ── */
  var sidebarToggle = document.getElementById("sidebarToggle");
  var docsSidebar = document.getElementById("docsSidebar");
  if (sidebarToggle && docsSidebar) {
    sidebarToggle.setAttribute("aria-expanded", "false");
    sidebarToggle.setAttribute("aria-controls", "docsSidebar");
    sidebarToggle.addEventListener("click", function () {
      var open = docsSidebar.classList.toggle("open");
      sidebarToggle.setAttribute("aria-expanded", open ? "true" : "false");
    });
  }

  /* ── Clipboard Copy Handler ── */
  function copyText(text, btn) {
    if (!text) return;
    var done = function () {
      var old = btn.getAttribute("data-label") || btn.textContent;
      btn.setAttribute("data-label", old);
      btn.classList.add("ok");
      btn.textContent = "Copied";
      clearTimeout(btn._copyTimer);
      btn._copyTimer = setTimeout(function () {
        btn.classList.remove("ok");
        btn.textContent = old;
      }, 1600);
    };
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(done).catch(function () {
        fallbackCopy(text, done);
      });
    } else {
      fallbackCopy(text, done);
    }
  }

  function fallbackCopy(text, onDone) {
    var ta = document.createElement("textarea");
    ta.value = text;
    ta.style.position = "fixed";
    ta.style.opacity = "0";
    document.body.appendChild(ta);
    ta.select();
    try {
      document.execCommand("copy");
      onDone();
    } catch (e) {}
    document.body.removeChild(ta);
  }

  function wireCopyButton(btn) {
    if (btn.dataset.copyWired) return;
    btn.dataset.copyWired = "1";
    btn.addEventListener("click", function () {
      var text = btn.getAttribute("data-copy");
      if (!text) {
        var pre = btn.closest("pre") || (btn.closest(".code-block") && btn.closest(".code-block").querySelector("pre"));
        if (pre) {
          var code = pre.querySelector("code");
          text = code ? code.textContent : pre.textContent;
        }
      }
      copyText(text, btn);
    });
  }

  document.querySelectorAll(".copy-btn").forEach(wireCopyButton);

  /* ── Auto-inject Copy Buttons into Docs <pre> Code Blocks ── */
  document.querySelectorAll(".prose pre").forEach(function (pre) {
    if (pre.querySelector(".copy-btn")) return;
    var code = pre.querySelector("code");
    if (!code) return;
    var raw = code.textContent.trim();
    if (!raw || raw.length < 6) return;
    var btn = document.createElement("button");
    btn.type = "button";
    btn.className = "copy-btn doc-copy-btn";
    btn.textContent = "Copy";
    btn.setAttribute("aria-label", "Copy code block");
    btn.setAttribute("data-copy", raw);
    wireCopyButton(btn);
    pre.appendChild(btn);
  });
})();
