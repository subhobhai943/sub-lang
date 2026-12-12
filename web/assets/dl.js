/* SUB site — OS detection + live latest-release asset links.
   Static hrefs stay pinned to v1.0.12 so the site works offline or with JS disabled;
   dl.js selects the detected OS tab and upgrades asset URLs to the latest GitHub Release. */
(function () {
  "use strict";
  var REPO = "subhobhai943/sub-lang";

  function detectOS() {
    var plat = (navigator.userAgentData && navigator.userAgentData.platform) || navigator.platform || "";
    if (window.SUBSiteLogic) {
      return window.SUBSiteLogic.detectOS(navigator.userAgent, plat);
    }
    var ua = navigator.userAgent + " " + plat;
    if (/Win(dows|32|64)/i.test(ua) || /WinNT/i.test(ua)) return "windows";
    if (/Mac/i.test(ua) && !/iPhone|iPad|iPod/i.test(ua)) return "macos";
    if (/FreeBSD|BSD/i.test(ua)) return "freebsd";
    if (/Linux|X11/i.test(ua)) return "linux";
    return null;
  }

  var detected = detectOS();
  var detectNote = document.getElementById("dlDetect");
  var osLabels = {
    linux: "Linux",
    macos: "macOS",
    windows: "Windows",
    freebsd: "FreeBSD"
  };

  if (detected && osLabels[detected]) {
    if (detectNote) {
      detectNote.textContent = "Detected platform: " + osLabels[detected] + ".";
    }
    /* Sync homepage OS download tabs & hero quick-install selector */
    var targetTab = document.querySelector('.os-tab[data-os="' + detected + '"]');
    if (targetTab) {
      targetTab.click();
    }
    if (detected === "windows") {
      if (typeof window.SUBSelectInstallOS === "function") {
        window.SUBSelectInstallOS("windows");
      } else {
        var winBtn = document.querySelector('[data-install-os="windows"]');
        if (winBtn) winBtn.click();
      }
    }
  }

  var PATTERNS = (window.SUBSiteLogic && window.SUBSiteLogic.RELEASE_PATTERNS) || {
    windows: [/windows.*x86_64\.msi$/i],
    macos: [/macos-arm64\.pkg$/i, /sub-macos-arm64\.tar\.gz$/i],
    linux: [/_amd64\.deb$/i, /_arm64\.deb$/i, /-1\.x86_64\.rpm$/i, /-1\.aarch64\.rpm$/i, /sub-linux-x86_64\.tar\.gz$/i, /sub-linux-arm64\.tar\.gz$/i],
    freebsd: [/sub-lang-.*-amd64\.pkg$/i, /sub-freebsd-x86_64\.tar\.gz$/i]
  };

  fetch("https://api.github.com/repos/" + REPO + "/releases/latest", {
    headers: { Accept: "application/vnd.github+json" }
  })
    .then(function (r) { return r.ok ? r.json() : Promise.reject(r.status); })
    .then(function (rel) {
      if (!rel || !rel.tag_name) return;
      document.querySelectorAll("[data-sub-version]").forEach(function (el) {
        el.textContent = rel.tag_name;
      });
      var ver = document.getElementById("dlVersion");
      if (ver) ver.textContent = rel.tag_name;
      var footerVer = document.getElementById("footerVersion");
      if (footerVer) footerVer.textContent = rel.tag_name;

      var names = (rel.assets || []).map(function (a) { return a.name; });
      var resolved = window.SUBSiteLogic
        ? window.SUBSiteLogic.matchReleaseAssets(names, PATTERNS, REPO, rel.tag_name)
        : null;

      Object.keys(PATTERNS).forEach(function (plat) {
        var panel = document.querySelector('.os-panel[data-os-panel="' + plat + '"]');
        if (!panel) return;
        var links = panel.querySelectorAll("a[data-asset-slot]");
        links.forEach(function (link) {
          var idx = parseInt(link.getAttribute("data-asset-slot"), 10);
          var url = resolved && resolved[plat] ? resolved[plat][idx] : null;
          if (!url && PATTERNS[plat][idx]) {
            var hit = names.find(function (n) { return PATTERNS[plat][idx].test(n); });
            if (hit) {
              url = "https://github.com/" + REPO + "/releases/download/" + rel.tag_name + "/" + hit.replace(/ /g, "%20");
            }
          }
          if (url) link.setAttribute("href", url);
        });
      });
    })
    .catch(function () { /* keep pinned v1.0.12 links */ });
})();
