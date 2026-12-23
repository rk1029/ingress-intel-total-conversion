// @author         rk1029
// @name           ESP32 display
// @category       Misc
// @version        0.4.1
// @description    Send the portals, links and fields of the current view to an ESP32-S3-Touch-LCD-7 on the local network (see esp32-display/README.md).

/* exported setup, changelog --eslint */
/* global IITC, L -- eslint */

var changelog = [
  {
    version: '0.4.1',
    changes: ['Tell the device how many portals, links and fields follow, so it reserves memory once'],
  },
  {
    version: '0.4.0',
    changes: ['A portal tapped on the device outside the IITC view moves the IITC map to it'],
  },
  {
    version: '0.3.1',
    changes: ['Selecting or closing a portal in IITC does the same on the device'],
  },
  {
    version: '0.3.0',
    changes: ['Tapping a portal on the device selects it in IITC'],
  },
  {
    version: '0.2.1',
    changes: ['Send after every map refresh also on IITC releases without IITC.hooks'],
  },
  {
    version: '0.2.0',
    changes: ['Send the base map to the device; Google base maps show as CartoDB Dark Matter there, and Esri Dark Gray when CARTO fails'],
  },
  {
    version: '0.1.0',
    changes: ['Initial release'],
  },
];

window.plugin.esp32Display = function () {};
const self = window.plugin.esp32Display;

self.KEY_SETTINGS = 'plugin-esp32-display';
self.PROTOCOL_VERSION = 1;

// the firmware reads at most this many entities of each kind (esp32-display/main/model.h)
self.MAX_PORTALS = 3000;
self.MAX_LINKS = 3000;
self.MAX_FIELDS = 2000;
self.MAX_TITLE = 64;

// shown on the device when the IITC base map is not a plain tile layer (Google maps, Bing...):
// IITC's own layer of this name, which carries the CARTO key set on IITC's API keys page
self.FALLBACK_LAYER_NAME = 'CartoDB Dark Matter';
// the device switches to this one when the base map answers with an HTTP error, e.g. when the CARTO key
// is over its monthly quota; it needs no key
self.ESRI_DARK_TILES = {
  url: 'https://server.arcgisonline.com/ArcGIS/rest/services/Canvas/World_Dark_Gray_Base/MapServer/tile/{z}/{y}/{x}',
  min: 0,
  max: 16,
  attr: '(c) Esri, HERE, Garmin, OpenStreetMap contributors',
};

// a moving map fires mapDataRefreshEnd often: send at most once in this many ms
self.SEND_DELAY = 1000;

self.settings = {
  url: '',
  enabled: true,
};

// how often to ask the device whether a portal was tapped there, and how long to wait after an error
self.POLL_INTERVAL = 1000;
self.POLL_RETRY = 5000;

self.status = { text: 'not sent yet', ok: null };
// the last selection event seen on the device; boot changes when the device restarts
self._poll = { boot: null, seq: null };
self._timer = null;
self._busy = false;
self._pending = false;

self.loadSettings = function () {
  try {
    const stored = JSON.parse(localStorage[self.KEY_SETTINGS] || '{}');
    Object.assign(self.settings, stored);
  } catch (e) {
    console.warn('ESP32 display: bad settings in localStorage', e);
  }
};

self.saveSettings = function () {
  localStorage[self.KEY_SETTINGS] = JSON.stringify(self.settings);
};

/**
 * Base URL of the device without the trailing slash, or '' when not configured.
 *
 * @returns {string}
 */
self.baseUrl = function () {
  let url = (self.settings.url || '').trim();
  if (!url) return '';
  if (!/^https?:\/\//i.test(url)) url = 'https://' + url;
  return url.replace(/\/+$/, '');
};

/**
 * Whether the segment from (lat1, lng1) to (lat2, lng2) may cross the box. A bounding box test:
 * it keeps a few segments that pass by a corner, which the device clips away anyway.
 */
const boxHit = function (box, lats, lngs) {
  const minLat = Math.min(...lats);
  const maxLat = Math.max(...lats);
  const minLng = Math.min(...lngs);
  const maxLng = Math.max(...lngs);
  return maxLat >= box.s && minLat <= box.n && maxLng >= box.w && minLng <= box.e;
};

/**
 * Whether the device can fetch the tiles of a layer by itself: a plain L.TileLayer with 256 px
 * tiles in the usual XYZ scheme. Google maps (GoogleMutant) and layers that build their URLs in code are not.
 *
 * @param {L.Layer} layer
 * @returns {boolean}
 */
self.isPlainTileLayer = function (layer) {
  if (!(layer instanceof L.TileLayer) || layer.getTileUrl !== L.TileLayer.prototype.getTileUrl) return false;
  const o = layer.options;
  return typeof layer._url === 'string' && /^https?:\/\//i.test(layer._url) && (o.tileSize || 256) === 256 && !o.zoomOffset && !o.tms && !o.zoomReverse;
};

/**
 * Attribution of a layer as plain ASCII-friendly text (the device font has no "©").
 *
 * @param {string} html
 * @returns {string}
 */
const plainAttribution = function (html) {
  const div = document.createElement('div');
  div.innerHTML = html || '';
  return div.textContent.replace(/©/g, '(c)').replace(/\s+/g, ' ').trim().slice(0, 120);
};

/**
 * The tile source for the device: the current IITC base map when the device can fetch it,
 * otherwise CartoDB Dark Matter; with Esri Dark Gray as the fallback for both.
 *
 * @returns {{url: string, min: number, max: number, attr: string, fallback: Object}}
 */
self.tileSource = function () {
  const entries = (window.layerChooser && window.layerChooser._layers) || [];
  const active = entries.find((d) => !d.overlay && window.map.hasLayer(d.layer));
  let layer = active && self.isPlainTileLayer(active.layer) ? active.layer : null;
  if (!layer) {
    // IITC's own CartoDB layer carries the API key set in IITC's options
    const dark = entries.find((d) => d.name === self.FALLBACK_LAYER_NAME);
    if (dark && self.isPlainTileLayer(dark.layer)) layer = dark.layer;
  }
  if (!layer) return Object.assign({}, self.ESRI_DARK_TILES);

  const o = layer.options;
  const subdomains = typeof o.subdomains === 'string' ? o.subdomains.split('') : o.subdomains || ['a'];
  // fill in the layer's own placeholders ({theme}, API keys...) and the subdomain; the device fills in {z} {x} {y}
  const url = layer._url.replace(/\{ *([\w-]+) *\}/g, (match, key) => {
    if (key === 's') return subdomains[0] || 'a';
    if (['x', 'y', 'z', '-y', 'r'].includes(key)) return '{' + key + '}';
    const value = o[key];
    return value === undefined || typeof value === 'function' ? match : String(value);
  });
  const source = {
    url: url,
    min: o.minNativeZoom !== undefined ? o.minNativeZoom : o.minZoom || 0,
    max: o.maxNativeZoom !== undefined ? o.maxNativeZoom : o.maxZoom !== undefined && o.maxZoom !== Infinity ? o.maxZoom : 18,
    attr: plainAttribution(o.attribution),
  };
  if (source.url !== self.ESRI_DARK_TILES.url) source.fallback = self.ESRI_DARK_TILES;
  return source;
};

/**
 * Builds the payload for POST /api/map from the entities IITC holds for the current view.
 *
 * @returns {Object}
 */
self.buildMapPayload = function () {
  const map = window.map;
  const center = map.getCenter();
  const view = map.getBounds();
  // a little margin, so a short pan on the device does not show an empty edge
  const padded = view.pad(0.2);
  const box = {
    n: Math.round(padded.getNorth() * 1e6),
    s: Math.round(padded.getSouth() * 1e6),
    e: Math.round(padded.getEast() * 1e6),
    w: Math.round(padded.getWest() * 1e6),
  };

  const portals = [];
  for (const guid in window.portals) {
    if (portals.length >= self.MAX_PORTALS) break;
    const p = window.portals[guid];
    const d = p.options.data;
    if (!boxHit(box, [d.latE6], [d.lngE6])) continue;
    const title = (d.title || '').slice(0, self.MAX_TITLE);
    portals.push([d.latE6, d.lngE6, p.options.team, d.level || 0, d.health || 0, d.resCount || 0, title, guid]);
  }

  const links = [];
  for (const guid in window.links) {
    if (links.length >= self.MAX_LINKS) break;
    const l = window.links[guid];
    const d = l.options.data;
    if (!boxHit(box, [d.oLatE6, d.dLatE6], [d.oLngE6, d.dLngE6])) continue;
    links.push([d.oLatE6, d.oLngE6, d.dLatE6, d.dLngE6, l.options.team]);
  }

  const fields = [];
  for (const guid in window.fields) {
    if (fields.length >= self.MAX_FIELDS) break;
    const f = window.fields[guid];
    const pts = f.options.data.points;
    const lats = pts.map((pt) => pt.latE6);
    const lngs = pts.map((pt) => pt.lngE6);
    if (!boxHit(box, lats, lngs)) continue;
    fields.push([pts[0].latE6, pts[0].lngE6, pts[1].latE6, pts[1].lngE6, pts[2].latE6, pts[2].lngE6, f.options.team]);
  }

  return {
    v: self.PROTOCOL_VERSION,
    view: {
      lat: Math.round(center.lat * 1e6),
      lng: Math.round(center.lng * 1e6),
      zoom: map.getZoom(),
      n: Math.round(view.getNorth() * 1e6),
      s: Math.round(view.getSouth() * 1e6),
      e: Math.round(view.getEast() * 1e6),
      w: Math.round(view.getWest() * 1e6),
    },
    // Lets the device size its arrays once instead of growing them while parsing
    counts: { portals: portals.length, links: links.length, fields: fields.length },
    selected: window.selectedPortal || '',
    tiles: self.tileSource(),
    portals: portals,
    links: links,
    fields: fields,
  };
};

/**
 * Builds the payload for POST /api/portal from the details of a portal.
 *
 * @param {string} guid
 * @param {Object} details - From IITC.portal.details.get(guid)
 * @returns {Object}
 */
self.buildPortalPayload = function (guid, details) {
  const portal = window.portals[guid];
  return {
    v: self.PROTOCOL_VERSION,
    guid: guid,
    title: (details.title || '').slice(0, 128),
    team: portal ? portal.options.team : window.teamStringToId(details.team),
    level: details.level || 0,
    health: details.health || 0,
    resCount: details.resCount || 0,
    owner: details.owner || '',
    latE6: details.latE6,
    lngE6: details.lngE6,
    mods: (details.mods || []).map((m) => (m ? [m.name || '', m.rarity || '', m.owner || ''] : null)),
    resonators: (details.resonators || []).map((r) => (r ? [r.level || 0, r.energy || 0, r.owner || ''] : null)),
  };
};

/**
 * Sends a payload. The body is text/plain, a "simple" request that needs no CORS preflight
 * (the device answers a preflight anyway, for browsers that ask for local network access).
 *
 * @param {string} path
 * @param {Object} payload
 * @returns {Promise<void>}
 */
self.post = async function (path, payload) {
  const base = self.baseUrl();
  if (!base) throw new Error('no device address set');
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), 10000);
  try {
    const response = await fetch(base + path, {
      method: 'POST',
      mode: 'cors',
      headers: { 'Content-Type': 'text/plain' },
      body: JSON.stringify(payload),
      signal: controller.signal,
    });
    if (!response.ok) throw new Error('HTTP ' + response.status);
  } finally {
    clearTimeout(timer);
  }
};

/**
 * Reads a JSON resource from the device. A GET without custom headers needs no CORS preflight.
 *
 * @param {string} path
 * @returns {Promise<Object>}
 */
self.get = async function (path) {
  const base = self.baseUrl();
  if (!base) throw new Error('no device address set');
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), 10000);
  try {
    const response = await fetch(base + path, { mode: 'cors', cache: 'no-store', signal: controller.signal });
    if (!response.ok) throw new Error('HTTP ' + response.status);
    return await response.json();
  } finally {
    clearTimeout(timer);
  }
};

self.setStatus = function (ok, text) {
  self.status = { ok: ok, text: text, time: new Date() };
  const el = document.getElementById('esp32-display-status');
  if (el) el.textContent = self.statusText();
};

self.statusText = function () {
  const time = self.status.time ? self.status.time.toLocaleTimeString() + ' ' : '';
  return time + self.status.text;
};

self.sendMap = async function () {
  if (!self.settings.enabled || !self.baseUrl()) return;
  // only one request at a time; a refresh that ends meanwhile sends once more afterwards
  if (self._busy) {
    self._pending = true;
    return;
  }
  self._busy = true;
  try {
    const payload = self.buildMapPayload();
    await self.post('/api/map', payload);
    self.setStatus(true, 'sent ' + payload.portals.length + ' portals, ' + payload.links.length + ' links, ' + payload.fields.length + ' fields');
  } catch (e) {
    self.setStatus(false, 'failed: ' + (e.name === 'AbortError' ? 'timeout' : e.message) + ' (open the address once to accept its certificate)');
  } finally {
    self._busy = false;
    if (self._pending) {
      self._pending = false;
      self.scheduleSend();
    }
  }
};

self.scheduleSend = function () {
  if (self._timer) clearTimeout(self._timer);
  self._timer = setTimeout(() => {
    self._timer = null;
    self.sendMap();
  }, self.SEND_DELAY);
};

// IITC selected another portal or closed the portal details: the device follows (a portal tapped on the device
// comes back here too, which the device ignores because it already shows that portal)
self.onPortalSelected = function (data) {
  if (!self.settings.enabled || !self.baseUrl()) return;
  self.post('/api/selection', { v: self.PROTOCOL_VERSION, guid: data.selectedPortalGuid || '' }).catch((e) => {
    self.setStatus(false, 'selection failed: ' + e.message);
  });
};

self.onPortalDetailsUpdated = function (data) {
  if (!self.settings.enabled || !self.baseUrl()) return;
  self.post('/api/portal', self.buildPortalPayload(data.guid, data.portalDetails)).catch((e) => {
    self.setStatus(false, 'portal failed: ' + e.message);
  });
};

/**
 * Follows a portal tapped (or deselected) on the device. Only events newer than the first answer count,
 * so opening IITC or restarting the device does not change the selection.
 *
 * A tapped portal outside the IITC view pans the map to it (keeping the zoom); the device then gets the new map,
 * centred on that portal.
 *
 * @param {{boot: number, seq: number, guid: string, latE6: number, lngE6: number}} event
 */
self.applySelection = function (event) {
  const known = self._poll.boot === event.boot;
  const changed = known && self._poll.seq !== event.seq;
  self._poll.boot = event.boot;
  self._poll.seq = event.seq;
  if (!changed) return;
  const guid = event.guid || null;
  if (guid && (event.latE6 || event.lngE6)) {
    const latlng = L.latLng(event.latE6 / 1e6, event.lngE6 / 1e6);
    if (!window.map.getBounds().contains(latlng)) window.map.panTo(latlng);
  }
  if (window.selectedPortal !== guid) window.renderPortalDetails(guid);
};

self.pollSelection = async function () {
  let delay = self.POLL_INTERVAL;
  // a hidden tab asks nothing; the last tap is applied when it shows again
  if (self.settings.enabled && self.baseUrl() && !document.hidden) {
    try {
      self.applySelection(await self.get('/api/selection'));
    } catch {
      delay = self.POLL_RETRY;
    }
  }
  setTimeout(self.pollSelection, delay);
};

self.showDialog = function () {
  const html = `
    <div id="esp32-display-dialog">
      <label>Device address<br>
        <input type="text" id="esp32-display-url" placeholder="https://192.168.1.50" style="width: 95%">
      </label>
      <p><label><input type="checkbox" id="esp32-display-enabled"> Send after every map refresh</label></p>
      <p>Status: <span id="esp32-display-status"></span></p>
      <p style="font-size: smaller">The device uses a self-signed certificate. Open its address once in this browser
      (or answer "continue" in IITC Mobile) and accept the certificate, otherwise the browser blocks the requests.</p>
    </div>`;

  window.dialog({
    html: html,
    id: 'plugin-esp32-display',
    title: 'ESP32 display',
    width: 'auto',
    buttons: {
      'Open device': function () {
        const base = self.baseUrl();
        if (base) window.open(base + '/', '_blank');
      },
      'Send now': function () {
        self.sendMap();
      },
      OK: function () {
        $(this).dialog('close');
      },
    },
  });

  const urlInput = document.getElementById('esp32-display-url');
  const enabledInput = document.getElementById('esp32-display-enabled');
  urlInput.value = self.settings.url;
  enabledInput.checked = self.settings.enabled;
  document.getElementById('esp32-display-status').textContent = self.statusText();

  urlInput.addEventListener('change', () => {
    self.settings.url = urlInput.value.trim();
    self.saveSettings();
    self._poll.boot = null;
    self.scheduleSend();
  });
  enabledInput.addEventListener('change', () => {
    self.settings.enabled = enabledInput.checked;
    self.saveSettings();
    if (self.settings.enabled) self.scheduleSend();
  });
};

var setup = function () {
  self.loadSettings();

  IITC.toolbox.addButton({
    label: 'ESP32 display',
    title: 'Send the map to an ESP32 touch display',
    action: self.showDialog,
  });

  // IITC.hooks is newer than the IITC releases many people run; fall back to window.addHook there
  const on = (event, callback) => {
    if (IITC.hooks && IITC.hooks.on) IITC.hooks.on(event, callback);
    else window.addHook(event, callback);
  };
  on('mapDataRefreshEnd', self.scheduleSend);
  on('portalSelected', self.onPortalSelected);
  on('portalDetailsUpdated', self.onPortalDetailsUpdated);
  on('baseLayerChanged', self.scheduleSend);

  self.pollSelection();
};
