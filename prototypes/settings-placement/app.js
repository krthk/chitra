"use strict";
const $ = (s) => document.querySelector(s);
const $$ = (s) => [...document.querySelectorAll(s)];
const app = $("#app");
const photos = Array.from({ length: 36 }, (_, i) => ({
  src: `assets/photo-${String(i + 1).padStart(2, "0")}.jpg`,
  name: [
    "Alpine morning",
    "Copenhagen waterfront",
    "Cherry blossom walk",
    "Emerald lake",
    "Paris at sunset",
    "Kyoto after dark",
    "Venice canal",
    "Iceland waterfall",
    "Bay Bridge lights",
    "Morning coffee",
    "Antelope Canyon",
    "Autumn leaves",
    "Alpine ridge",
    "Tokyo temple",
    "Hong Kong lights",
    "Spring blossoms",
    "Mountain peaks",
    "Pacific coast",
    "Kyoto pagoda",
    "Temple garden",
    "Sakura sky",
    "Cherry blossom branch",
    "Northern landscape",
    "Quiet moments",
    "City walk",
    "Weekend away",
    "Spring light",
    "Coastal afternoon",
    "Travel journal",
    "Garden path",
    "Mountain air",
    "Evening glow",
    "Along the water",
    "A little adventure",
    "Open sky",
    "Last light",
  ][i],
  favorite: i % 4 === 0,
  video: [4, 16, 27, 31].includes(i),
  live: [2, 12, 22, 32].includes(i),
}));
const albums = [
  ["Swiss Alps", 14, 0],
  ["Nordic Coast", 14, 1],
  ["Kyoto & Tokyo", 13, 2],
  ["California Coast", 14, 8],
  ["European Streets", 13, 6],
  ["Everyday Moments", 8, 9],
  ["Nature & Gardens", 15, 11],
  ["Night & Sky", 9, 14],
];
$("#album-items").innerHTML = albums
  .map(
    ([name, count, img]) =>
      `<button class="nav-item album" data-view="${name}"><img src="${photos[img].src}" alt=""><span>${name.replace("&", "&amp;")}</span><small>${count}</small></button>`,
  )
  .join("");
let option = 1,
  view = "All Photos",
  mode = "Days",
  lastFocus = null,
  toastTimer,
  paused = false;
const preferences = { cache: "Automatic", grouping: "Days", muted: true };
const notes = {
  1: [
    "One click to Preferences. No dedicated footer.",
    "The header holds both app settings and iCloud status. Try the syncing state to check its density.",
  ],
  2: [
    "An app menu with all four proposed actions. Click “Chitra” to close or reopen it.",
    "Preferences takes two clicks. The app name provides a home for shortcuts, diagnostics, and About.",
  ],
  3: [
    "One click to Preferences, even with the sidebar hidden.",
    "Settings shares the main toolbar with photo actions. Collapse the sidebar to try its strongest advantage.",
  ],
};
function svg(name) {
  return `<svg aria-hidden="true"><use href="#${name}"/></svg>`;
}
function toast(message) {
  clearTimeout(toastTimer);
  $("#toast").textContent = message;
  $("#toast").hidden = false;
  toastTimer = setTimeout(() => ($("#toast").hidden = true), 3200);
}
function closePopovers() {
  $("#app-menu").hidden = true;
  $("#sync-popover").hidden = true;
  $("#brand-menu").setAttribute("aria-expanded", "false");
  $("#sync-button").setAttribute("aria-expanded", "false");
}
function openMenu(focus = false) {
  const opening = $("#app-menu").hidden;
  closePopovers();
  if (opening) {
    $("#app-menu").hidden = false;
    $("#brand-menu").setAttribute("aria-expanded", "true");
    if (focus) $("#app-menu button").focus();
  }
}
function setOption(n) {
  closePopovers();
  option = n;
  app.dataset.option = n;
  app.classList.remove("sidebar-hidden");
  $$(".option").forEach((b) => {
    b.classList.toggle("selected", +b.dataset.option === n);
    b.setAttribute("aria-pressed", String(+b.dataset.option === n));
  });
  $("#placement-note").textContent = notes[n][0];
  $("#tradeoff").textContent = notes[n][1];
  if (n === 2) openMenu();
}
function renderGallery() {
  let selected = photos;
  if (view === "Favorites") selected = photos.filter((p) => p.favorite);
  else if (view === "Videos") selected = photos.filter((p) => p.video);
  else if (view === "Live Photos") selected = photos.filter((p) => p.live);
  else if (!["All Photos", "iCloud Photos", "Places", "Trips"].includes(view)) {
    const album = albums.find((a) => a[0] === view);
    selected = photos.slice(
      album?.[2] || 0,
      (album?.[2] || 0) + (album?.[1] || 8),
    );
  }
  const dates = [
    "Sunday, May 24, 2026",
    "Saturday, May 23, 2026",
    "Thursday, May 21, 2026",
    "Tuesday, May 19, 2026",
  ];
  const groups =
    mode === "Days"
      ? Array.from({ length: Math.ceil(selected.length / 10) }, (_, i) => ({
          title: dates[i] || "Monday, May 18, 2026",
          items: selected.slice(i * 10, i * 10 + 10),
        }))
      : [
          {
            title:
              mode === "Years" ? "2026" : mode === "Months" ? "May 2026" : view,
            items: selected,
          },
        ];
  $("#gallery").innerHTML = groups
    .map(
      (g) =>
        `<section class="photo-section"><h3>${g.title}<small>${g.items.length} items</small></h3><div class="photo-grid">${g.items.map((p) => `<button class="photo" data-photo="${photos.indexOf(p)}" aria-label="Open ${p.name}"><img src="${p.src}" alt="${p.name}" loading="lazy">${p.video ? '<span class="photo-badge">▷ 0:06</span>' : p.live ? '<span class="photo-badge">◉ LIVE</span>' : ""}${p.favorite ? '<span class="favorite">♥</span>' : ""}</button>`).join("")}</div></section>`,
    )
    .join("");
  $("#view-title").textContent = view;
  $("#photo-count").textContent =
    view === "All Photos" ? "100 photos" : `${selected.length} photos`;
  $("#library-status").textContent =
    view === "All Photos"
      ? "100 photos · 4 videos"
      : `${selected.length} sample photos`;
  $("#gallery").scrollTop = 0;
}
function setSync(state) {
  app.classList.toggle("is-syncing", state === "syncing" && !paused);
  $("#sync-banner").hidden = state !== "offline";
  const labels = {
    connected: ["iCloud connected", "Your library is up to date."],
    syncing: ["Syncing library…", "Updating your photo library."],
    offline: [
      "Can’t reach iCloud",
      "Your cached library is available offline.",
    ],
  };
  const [title, description] = paused
    ? ["Library updates paused", "Photos you open can still download."]
    : labels[state];
  $("#sync-title").textContent = title;
  $("#sync-description").textContent = description;
  $("#sync-button").title = title;
  $("#sync-button").setAttribute("aria-label", title);
  $("#pause-action").innerHTML =
    `${paused ? "Resume" : "Pause"} library updates <kbd>Shift+R</kbd>`;
}
function openDialog(type) {
  lastFocus = document.activeElement;
  closePopovers();
  app.classList.toggle("viewer-dialog", type === "photo");
  const content = $("#dialog-content");
  const titles = {
    preferences: "Preferences",
    shortcuts: "Keyboard shortcuts",
    diagnostics: "Diagnostics",
    about: "About Chitra",
    photo: photos[+app.dataset.photo || 0].name,
    info: "Photo information",
    export: "Export photo",
  };
  $("#dialog-title").textContent = titles[type];
  if (type === "preferences") {
    content.innerHTML = `<h3>Library & storage</h3><label class="setting-row"><span>Cache limit<small>Space used for photos on this computer</small></span><select id="pref-cache"><option>Automatic</option><option>10 GB</option><option>20 GB</option><option>50 GB</option></select></label><label class="setting-row"><span>Default grid view</span><select id="pref-grouping"><option>Days</option><option>Months</option><option>Years</option><option>All Photos</option></select></label><label class="setting-row"><span>Start videos muted</span><input id="pref-muted" type="checkbox"></label><p>Preview settings apply only to this prototype.</p><div class="dialog-actions"><button id="cancel-preferences">Cancel</button><button class="primary" id="save-preferences">Save</button></div>`;
    $("#pref-cache").value = preferences.cache;
    $("#pref-grouping").value = preferences.grouping;
    $("#pref-muted").checked = preferences.muted;
    $("#cancel-preferences").onclick = () => $("#dialog").close();
    $("#save-preferences").onclick = () => {
      preferences.cache = $("#pref-cache").value;
      preferences.grouping = $("#pref-grouping").value;
      preferences.muted = $("#pref-muted").checked;
      $("#dialog").close();
      toast("Preferences saved for this preview");
    };
  } else if (type === "shortcuts") {
    content.innerHTML = `<div class="shortcut-list"><span>Preferences</span><kbd>Ctrl+,</kbd><span>Toggle sidebar</span><kbd>S</kbd><span>Refresh library</span><kbd>R</kbd><span>Pause or resume updates</span><kbd>Shift+R</kbd><span>Diagnostics</span><kbd>D</kbd><span>Keyboard shortcuts</span><kbd>?</kbd><span>Close dialog or menu</span><kbd>Esc</kbd></div>`;
  } else if (type === "diagnostics") {
    content.innerHTML = `<div class="diagnostic-state">${$("#sync-title").textContent}</div><div class="setting-row"><span>Library</span><span>CC0 sample catalog</span></div><div class="setting-row"><span>Photos</span><span>100 sample items</span></div><div class="setting-row"><span>Storage mode</span><span>Optimize Storage</span></div><div class="setting-row"><span>Cache limit</span><span>${preferences.cache}</span></div><p>Sample diagnostic information. No account is connected.</p>`;
  } else if (type === "about") {
    content.innerHTML = `<div class="about"><div class="app-monogram">C</div><h3>Chitra</h3><p>iCloud Photos for Linux</p><p>Settings placement study · Preview build</p><p>Fast. Focused. Yours.</p></div>`;
  } else if (type === "photo") {
    const p = photos[+app.dataset.photo];
    content.innerHTML = `<img class="viewer-image" src="${p.src}" alt="${p.name}">`;
  } else if (type === "info") {
    content.innerHTML = `<img class="viewer-image" style="max-height:210px" src="${photos[0].src}" alt="Alpine morning"><div class="setting-row"><span>Alpine morning</span><span>JPEG image</span></div><div class="setting-row"><span>Date</span><span>May 24, 2026</span></div><p>Sample photo metadata.</p>`;
  } else {
    content.innerHTML =
      "<p>In Chitra, this opens the export flow for the selected photo. This placement study keeps all actions local.</p>";
  }
  if (!$("#dialog").open) $("#dialog").showModal();
}
$$(".option").forEach((b) => (b.onclick = () => setOption(+b.dataset.option)));
$("#brand-menu").onclick = () => openMenu();
$("#brand-menu").onkeydown = (e) => {
  if (e.key === "ArrowDown") {
    e.preventDefault();
    if ($("#app-menu").hidden) openMenu(true);
    else $("#app-menu button").focus();
  }
};
$("#app-menu").onkeydown = (e) => {
  const buttons = $$("#app-menu button");
  const i = buttons.indexOf(document.activeElement);
  if (["ArrowDown", "ArrowUp", "Home", "End"].includes(e.key)) {
    e.preventDefault();
    buttons[
      e.key === "Home"
        ? 0
        : e.key === "End"
          ? buttons.length - 1
          : (i + (e.key === "ArrowDown" ? 1 : -1) + buttons.length) %
            buttons.length
    ].focus();
  }
};
$$("[data-dialog]").forEach(
  (b) => (b.onclick = () => openDialog(b.dataset.dialog)),
);
$("#header-gear").onclick = $("#toolbar-gear").onclick = () =>
  openDialog("preferences");
$("#close-dialog").onclick = () => $("#dialog").close();
$("#dialog").addEventListener("close", () => {
  app.classList.remove("viewer-dialog");
  if (lastFocus && !lastFocus.closest("[hidden]")) lastFocus.focus();
  else if (option === 2) $("#brand-menu").focus();
});
$("#dialog").addEventListener("click", (e) => {
  if (e.target === $("#dialog")) {
    const r = e.target.getBoundingClientRect();
    if (
      e.clientX < r.left ||
      e.clientX > r.right ||
      e.clientY < r.top ||
      e.clientY > r.bottom
    )
      e.target.close();
  }
});
$("#toggle-sidebar").onclick = () => {
  closePopovers();
  app.classList.toggle("sidebar-hidden");
};
$("#theme-toggle").onclick = () => {
  const light = app.dataset.theme !== "light";
  app.dataset.theme = light ? "light" : "dark";
  $("#theme-toggle span").textContent = light ? "Dark theme" : "Light theme";
};
$("#window-size").onchange = (e) =>
  app.classList.toggle("compact", e.target.value === "compact");
$("#sync-state").onchange = (e) => {
  paused = false;
  setSync(e.target.value);
};
$("#sync-button").onclick = () => {
  const opening = $("#sync-popover").hidden;
  closePopovers();
  $("#sync-popover").hidden = !opening;
  $("#sync-button").setAttribute("aria-expanded", String(opening));
};
function refresh() {
  if ($("#sync-state").value === "offline") {
    $("#sync-state").value = "connected";
    setSync("connected");
    toast("Connection restored for preview");
  } else toast("Library is up to date");
}
$("#retry").onclick =
  $("#refresh").onclick =
  $("#check-now").onclick =
    () => {
      closePopovers();
      refresh();
    };
function pause() {
  paused = !paused;
  setSync($("#sync-state").value);
}
$("#pause-sync").onclick = $("#pause-action").onclick = pause;
$("#expand-preview").onclick = async () => {
  if (document.fullscreenElement) await document.exitFullscreen();
  else await app.requestFullscreen();
};
$$(".nav-item").forEach(
  (b) =>
    (b.onclick = () => {
      view = b.dataset.view;
      $$(".nav-item").forEach((n) => n.classList.toggle("active", n === b));
      closePopovers();
      renderGallery();
      if (view === "Places")
        toast("Places uses sample photos in this placement study");
    }),
);
$$("[data-mode]").forEach(
  (b) =>
    (b.onclick = () => {
      mode = b.dataset.mode;
      $$("[data-mode]").forEach((n) => n.classList.toggle("active", n === b));
      renderGallery();
    }),
);
$("#gallery").onclick = (e) => {
  const b = e.target.closest("[data-photo]");
  if (b) {
    app.dataset.photo = b.dataset.photo;
    openDialog("photo");
  }
};
$$("[data-action]").forEach(
  (b) => (b.onclick = () => openDialog(b.dataset.action)),
);
document.addEventListener("click", (e) => {
  if (
    !e.target.closest(
      "#app-menu,#brand-menu,#sync-button,#sync-popover,.option",
    )
  )
    closePopovers();
});
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape") {
    if (!$("#app-menu").hidden) {
      closePopovers();
      $("#brand-menu").focus();
    } else closePopovers();
    return;
  }
  const typing = /INPUT|SELECT|TEXTAREA/.test(e.target.tagName);
  if (typing) return;
  if ((e.ctrlKey || e.metaKey) && e.key === ",") {
    e.preventDefault();
    openDialog("preferences");
    return;
  }
  if ($("#dialog").open) return;
  if (e.ctrlKey || e.metaKey || e.altKey) return;
  if (e.key.toLowerCase() === "s") $("#toggle-sidebar").click();
  else if (e.key === "?") openDialog("shortcuts");
  else if (e.key.toLowerCase() === "d") openDialog("diagnostics");
  else if (e.key.toLowerCase() === "r") {
    if (e.shiftKey) pause();
    else refresh();
  }
});
renderGallery();
setSync("connected");
setOption(
  [1, 2, 3].includes(Number(new URLSearchParams(location.search).get("option")))
    ? Number(new URLSearchParams(location.search).get("option"))
    : 1,
);
