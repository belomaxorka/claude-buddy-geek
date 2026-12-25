// Show which firmware version the button installs.
fetch("firmware/manifest.json").then((r) => r.json()).then((m) => {
  document.getElementById("version").textContent = m.version;
}).catch(() => {});
