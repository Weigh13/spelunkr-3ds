// Glue between the 3DS app (C) and spelunkr.tv's published data.
// The schedule comes from spelunkr's own timetable (data.spelunkr.tv/timetable.json
// and its per-channel day files, rebuilt every minute so they always match the
// site) - no copy of spelunkr's scheduler ships with the app (their request).
// C passes plain strings in and gets small JSON strings back.

// The engine number spelunkr stamps on its files. The app was written against 5, but
// a newer number alone is no reason to stop: spelunkr bumped lineup.json to 6 on
// 2026-12-27 with every field the app reads unchanged, and the hard check took every
// copy of the app off the air. Now the app reads what it understands, notes the newer
// number for the log, and only fails if a field it needs is really missing.
var MAX_ENGINE = 5;
var newestEngine = 0;
function noteEngine(n) { if (typeof n === 'number' && n > newestEngine) newestEngine = n; }
function engineNote() { return newestEngine > MAX_ENGINE ? String(newestEngine) : ''; }
function formatError(what) { return new Error('spelunkr.tv changed its data format (' + what + ')'); }
var lineup = null;        // parsed lineup.json
var timetable = null;     // parsed timetable.json (the index of day files)
var staged = {};          // day-file path -> text (until loadChannel parses it)
var dayRows = {};         // channel id -> rows (sorted by start) from its loaded day files
var guides = {};          // guide day-file path -> parsed guide (kept: one per day)
var nowMs = 0;            // the server-corrected time, set by C before loading
var wantGuide = false;    // only the guide worker needs the (large) guide files

function setLineup(text) {
  var data = JSON.parse(text);
  if (!data || !Array.isArray(data.channels)) throw formatError('lineup has no channel list');
  noteEngine(data.engine);
  data.channels = data.channels
    .filter(function (c) { return c && c.id && c.dial != null && !c.debugOnly && !c.comingSoon; })
    .sort(function (a, b) { return a.dial - b.dial; });
  if (!data.channels.length) throw formatError('lineup has no channels the app can read');
  lineup = data;
  return JSON.stringify(data.channels.map(function (c) {
    return { id: c.id, dial: c.dial, name: c.name, color: c.color || '#2A3580', description: c.description || '' };
  }));
}

function channel(id) {
  for (var i = 0; i < lineup.channels.length; i++) if (lineup.channels[i].id === id) return lineup.channels[i];
  throw new Error('no such channel: ' + id);
}

function setTimetable(text) {
  var t = JSON.parse(text);
  if (t.format !== 1) throw formatError('timetable format ' + t.format);
  if (!t.channels || typeof t.channels !== 'object') throw formatError('timetable has no channels');
  noteEngine(t.engine);
  timetable = t;
  return true;
}
function setNow(ms) { nowMs = ms; return true; }
function setWantGuide() { wantGuide = true; return true; }
function dayKey(ms) { return new Date(ms).toISOString().slice(0, 10); }   // days are UTC

// Day files a channel needs right now (C fetches/caches them, then stage()s them):
// today's, plus tomorrow's near the end of the day (a program crossing midnight,
// "up next"). Kept under the old name - the C side calls manifestsFor().
function manifestsFor(id) {
  if (!timetable) throw new Error('timetable not loaded');
  var c = timetable.channels[id];
  if (!c) throw new Error('channel not in the timetable: ' + id);
  var at = nowMs || Date.now(), today = dayKey(at), tomorrow = dayKey(at + 86400000);
  var nearEnd = at > Date.parse(today + 'T00:00:00Z') + 18 * 3600000;
  var out = [];
  if (wantGuide && timetable.guide && timetable.guide[today]) {
    // Guide rows come from spelunkr's guide file, which covers every channel: no need
    // for each channel's (larger) day file here.
    [today].concat(nearEnd ? [tomorrow] : []).forEach(function (k) {
      var g = timetable.guide[k];
      if (g && !guides[g]) out.push(g);
    });
    return JSON.stringify(out);
  }
  if (c.days[today]) out.push(c.days[today]);
  if (nearEnd && c.days[tomorrow]) out.push(c.days[tomorrow]);
  if (!out.length) {                               // clock far off: the nearest day there is
    var keys = Object.keys(c.days).sort();
    if (keys.length) out.push(c.days[keys[at < Date.parse(keys[0]) ? 0 : keys.length - 1]]);
  }
  if (wantGuide && timetable.guide) {
    [today].concat(nearEnd ? [tomorrow] : []).forEach(function (k) {
      var g = timetable.guide[k];
      if (g && !guides[g]) out.push(g);
    });
  }
  return JSON.stringify(out);
}

function platformFor(path) { return ''; }          // (manifest-era hook: nothing to add)

function validPath(p) { return /^timetable\/[a-zA-Z0-9_.\/-]+\.json$/.test(p) && p.indexOf('..') < 0; }

function stage(path, text) {
  if (!validPath(path)) throw new Error('bad timetable path ' + path);
  if (/^timetable\/guide\//.test(path)) {
    var g = JSON.parse(text);
    noteEngine(g.engine);
    // spelunkr re-issues a day's guide during the day (new content hash, same day). Drop any
    // other file for this day first: sorting by name compared the random hashes, so a new
    // version could be the one thrown away, leaving the guide on an out-of-date schedule.
    var day = path.slice(16, 26);                  // timetable/guide/YYYY-MM-DD-<hash>.json
    Object.keys(guides).forEach(function (k) { if (k !== path && k.slice(16, 26) === day) delete guides[k]; });
    guides[path] = g;                              // keep today's and tomorrow's (both needed near midnight)
    var keys = Object.keys(guides).sort();         // (one file per day now, so this sorts by day)
    while (keys.length > 2) delete guides[keys.shift()];   // (older days dropped: memory)
    return true;
  }
  staged[path] = text;
  return true;
}

function loadChannel(id) {
  var rows = [], seen = {};
  Object.keys(staged).forEach(function (path) {
    var d = JSON.parse(staged[path]);
    noteEngine(d.engine);
    if (d.channel && d.channel !== id) return;
    (d.rows || []).forEach(function (r) { if (!seen[r.key + '@' + r.startMs]) { seen[r.key + '@' + r.startMs] = 1; rows.push(r); } });
  });
  rows.sort(function (a, b) { return a.startMs - b.startMs; });
  if (!rows.length) {
    if (wantGuide && Object.keys(guides).length) { delete dayRows[id]; return true; }   // guide file only
    throw new Error('no timetable rows for ' + id);
  }
  dayRows[id] = rows;
  return true;
}

function unloadChannel(id) { delete dayRows[id]; }
function clearStaged() { staged = {}; }

function archiveFile(id, file) {
  return 'https://archive.org/download/' + encodeURIComponent(id) + '/' + file.split('/').map(encodeURIComponent).join('/');
}

function titleOf(item) {
  return item.title || (item.type === 'ad' ? 'A word from the past' : item.type === 'up-next' ? 'Up next' : 'Station break');
}

function rowAt(rows, atMs) {
  var lo = 0, hi = rows.length - 1;
  while (lo <= hi) {
    var mid = (lo + hi) >> 1, r = rows[mid];
    if (atMs < r.startMs) hi = mid - 1;
    else if (atMs >= r.startMs + r.lengthMs) lo = mid + 1;
    else return mid;
  }
  return -1;
}
function rowTitle(r) {
  if (!r) return '';
  if (r.type === 'tape') return r.tape.title || 'Untitled';
  if (r.type === 'ad') return 'A word from the past';
  if (r.type === 'upnext') return 'Up next';
  return 'Station break';
}

// Everything the tuner needs to play channel `id` at Unix time `atMs`, from the
// timetable row on at that moment (same fields as the engine-era answer).
function tune(id, atMs) {
  var c = channel(id), rows = dayRows[id];
  if (!rows) throw new Error('channel not loaded: ' + id);
  var i = rowAt(rows, atMs);
  if (i < 0) throw new Error('nothing scheduled on ' + id + ' at ' + new Date(atMs).toISOString());
  var row = rows[i], next = rows[i + 1], offMs = atMs - row.startMs;
  var type = row.type === 'tape' ? 'video' : row.type === 'upnext' ? 'up-next' : row.type;
  var r = {
    key: row.key, type: type, title: rowTitle(row), year: '',
    startMs: row.startMs, endMs: row.startMs + row.lengthMs, offset: offMs / 1000,
    channel: { id: c.id, dial: c.dial, name: c.name, color: c.color || '#2A3580' },
    nextTitle: rowTitle(next),
    archiveId: '', file: '', url: '', seek: 0, needsLookup: false,   // video / ad
    cards: [], audioUrl: '', audioSeek: 0                            // station breaks
  };
  r.videoKey = '';
  if (row.type === 'tape') {
    var t = row.tape;
    r.year = t.year || '';
    r.videoKey = t.key || t.id || '';
    r.archiveId = t.id || '';
    r.url = t.url || '';
    r.seek = ((t.fileStartMs || 0) + (row.inMs || 0) + offMs) / 1000;
    r.moov = t.moov || 0;                          // its index size (bytes): big = slow to tune
  } else if (row.type === 'ad' && row.ad) {
    var a = row.ad;
    r.year = a.year || '';
    r.videoKey = a.key || '';
    r.archiveId = a.tape || '';
    r.url = a.url || '';
    r.seek = ((a.fileStartMs || 0) + (row.inMs || 0) + offMs) / 1000;
  } else if (row.type === 'upnext') {
    var nt = row.next && row.next.title ? row.next.title : rowTitle(next);
    r.cards = [{ text: 'UP NEXT\n' + (nt || c.name), start: 0, end: row.lengthMs }];
    if (row.sting && row.sting.url) {
      r.audioUrl = row.sting.url;
      r.audioSeek = ((row.sting.trackOffsetMs || 0) + offMs) / 1000;
    }
  } else {                                         // a station break: cards + music
    (row.slides || []).forEach(function (sl) { r.cards.push({ text: sl.text, start: sl.startMs, end: sl.endMs }); });
    var music = (row.music || []).filter(function (m) { return m && m.url; });
    var m = null;
    music.forEach(function (x) { if (!m && offMs < x.toMs) m = x; });
    if (m) {
      r.audioUrl = m.url;
      r.audioSeek = ((m.trackOffsetMs || 0) + Math.max(0, offMs - (m.fromMs || 0))) / 1000;
      r.audioFallbacks = (m.fallbacks || []).filter(function (f) { return f && f.url; }).slice(0, 3).map(function (f) { return f.url; });
    }
  }
  return JSON.stringify(r);
}

// Picks the best playable MP4 from archive.org/metadata/<id> when a manifest
// item has no direct mp4 name. Returns a download URL or "".
function pickFile(id, metadataText) {
  var data = JSON.parse(metadataText);
  var files = (data.files || []).filter(function (f) { return /\.(mp4|m4v)$/i.test(f.name); });
  var pick = null;
  ['h.264 IA', 'h.264', '512Kb MPEG4'].forEach(function (fmt) {
    if (!pick) files.forEach(function (f) { if (!pick && f.format === fmt) pick = f; });
  });
  pick = pick || files[0];
  return pick ? archiveFile(id, pick.name) : '';
}

// Guide row: what's on now and the next real program - from the day's guide file
// (spelunkr's own, all channels), or else from the channel's day rows.
function guideRow(id, atMs) {
  var list = [], seen = {};
  Object.keys(guides).forEach(function (p) {
    ((guides[p].channels || {})[id] || []).forEach(function (e) { if (!seen[e.startMs]) { seen[e.startMs] = 1; list.push(e); } });
  });
  list.sort(function (a, b) { return a.startMs - b.startMs; });
  var now = null, next = null, i;
  if (list && list.length) {
    for (i = 0; i < list.length; i++) {
      var e = list[i];
      if (atMs >= e.startMs && atMs < e.startMs + e.lengthMs) { now = e; next = list[i + 1] || null; break; }
      if (e.startMs > atMs) {
        // In a break between programs. A short one (< 2 min) shows the program about to
        // start, as TV guides do: tuning usually lands after the break anyway.
        if (e.startMs - atMs < 120000) { now = e; next = list[i + 1] || null; } else next = e;
        break;
      }
    }
    if (now || next) {
      return JSON.stringify({
        id: id, title: now ? now.title : 'Station break', year: now ? (now.year || '') : '', type: now ? 'video' : 'break',
        endMs: now ? now.startMs + now.lengthMs : next.startMs,
        nextTitle: next ? next.title : '', nextStartMs: next ? next.startMs : 0
      });
    }
  }
  var rows = dayRows[id];
  if (!rows) throw new Error('channel not loaded: ' + id);
  var k = rowAt(rows, atMs);
  if (k < 0) throw new Error('nothing scheduled on ' + id);
  var r = rows[k], nx = null;
  for (i = k + 1; i < rows.length && !nx; i++) if (rows[i].type === 'tape') nx = rows[i];
  return JSON.stringify({
    id: id, title: rowTitle(r), year: r.type === 'tape' ? (r.tape.year || '') : '', type: r.type === 'tape' ? 'video' : r.type,
    endMs: r.startMs + r.lengthMs, nextTitle: nx ? rowTitle(nx) : '', nextStartMs: nx ? nx.startMs : 0
  });
}

// C-friendly encoding: one "key<TAB>value" per line; cards as card<TAB>start<TAB>end<TAB>text.
// Newlines and tabs inside values become \n and spaces.
function esc(v) { return String(v === undefined || v === null ? '' : v).replace(/\t/g, ' ').replace(/\r?\n/g, '\\n'); }
function lines(obj) {
  var out = [];
  Object.keys(obj).forEach(function (k) {
    var v = obj[k];
    if (k === 'cards') v.forEach(function (c) { out.push('card\t' + c.start + '\t' + c.end + '\t' + esc(c.text)); });
    else if (k === 'audioFallbacks') v.forEach(function (u) { out.push('audioFallback\t' + esc(u)); });
    else if (k === 'channel') Object.keys(v).forEach(function (ck) { out.push('channel.' + ck + '\t' + esc(v[ck])); });
    else out.push(k + '\t' + esc(v));
  });
  return out.join('\n') + '\n';
}
function tuneLines(id, atMs) { return lines(JSON.parse(tune(id, atMs))); }
function guideLines(id, atMs) { return lines(JSON.parse(guideRow(id, atMs))); }
function channelsLines() {
  return lineup.channels.map(function (c) {
    return [c.id, c.dial, esc(c.name), c.color || '#2A3580', esc(c.description || '')].join('\t');
  }).join('\n') + '\n';
}

// data.spelunkr.tv/live.json -> "channelId<TAB>watching" lines
function liveLines(text) {
  var d = JSON.parse(text), by = d.byChannel || {};
  return Object.keys(by).map(function (k) { return k + '\t' + (by[k] | 0); }).join('\n') + '\n';
}
// data.spelunkr.tv/recent-reactions.json -> "archiveId<TAB>seconds<TAB>emoji" lines
function reactionLines(text) {
  var d = JSON.parse(text);
  return (d.rows || []).map(function (r) { return esc(r.video_id) + '\t' + (+r.timestamp_s || 0) + '\t' + esc(r.emoji); }).join('\n') + '\n';
}

// archive.org keeps every item on two storage servers (d1, d2). Given the
// item's metadata and the tape URL, returns the same file on the server we
// are NOT using now, or "".
function mirrorUrl(metadataText, tapeUrl, avoidHost) {
  var d = JSON.parse(metadataText);
  var m = /\/download\/[^\/]+\/(.*)$/.exec(tapeUrl) || /\/items\/[^\/]+\/(.*)$/.exec(tapeUrl);
  if (!m || !d.dir) return '';
  var hosts = [d.d1, d.d2].filter(function (h) { return h && h !== avoidHost; });
  return hosts.length ? 'https://' + hosts[0] + d.dir + '/' + m[1] : '';
}

// Reactions: find the website's script bundle, then its public database
// address and key (the same values every visitor's browser uses).
function findBundle(html) {
  var m = /<script[^>]+src="(\/assets\/index-[^"]+\.js)"/.exec(html);
  return m ? m[1] : '';
}
function findSupabase(js) {
  var u = /https:\/\/[a-z0-9]{10,}\.supabase\.co/.exec(js);
  var k = /sb_publishable_[A-Za-z0-9_\-]{10,}/.exec(js) || /eyJ[A-Za-z0-9_\-]+\.[A-Za-z0-9_\-]+\.[A-Za-z0-9_\-]+/.exec(js);
  return (u && k) ? u[0] + '\t' + k[0] : '';
}

// ---- Read-only chat (Discord via WidgetBot's public API; reading needs no sign-in)
var chatRooms = null;
function setChatRooms(text) { chatRooms = JSON.parse(text); return true; }
// Rooms discovered live from the Discord server's channel list (WidgetBot's
// public "Channels" query): every channel's room is named "<3-digit dial>-<id>",
// e.g. "050-final-frontier", so new channels get chat automatically. The
// built-in list is the fallback.
var liveRooms = {};
var liveRoomsLoaded = false;
function channelsQueryBody(guild) {
  return JSON.stringify({ query: 'query Channels($guild: String!) { guild(id: $guild) { channels { __typename name id } } }', variables: { guild: guild } });
}
function setLiveRooms(text) {
  var d = JSON.parse(text);
  var list = d && d.data && d.data.guild && d.data.guild.channels;
  if (!list) return 0;
  var n = 0;
  liveRooms = {};
  list.forEach(function (c) {
    if (c.__typename !== 'TextChannel' && c.__typename !== 'AnnouncementChannel') return;
    var m = /^\d+-(.+)$/.exec(String(c.name || ''));
    if (m) { liveRooms[m[1]] = c.id; n++; }
  });
  liveRoomsLoaded = n > 0;
  return n;
}
function chatRoom(channelId) {
  if (liveRooms[channelId]) return liveRooms[channelId];
  return chatRooms && chatRooms.rooms[channelId] ? chatRooms.rooms[channelId] : '';
}
function chatGuild() { return chatRooms ? chatRooms.guild : ''; }
function chatQueryBody(guild, room, limit) {
  var q = 'query M($guild:String!,$channel:String!,$limit:Int){ channel: channelV2(id:$channel, guild:$guild){ id ' +
    '... on TextChannel { messageBunch(limit:$limit){ messages { id content createdAt author { name } attachments { url } } } } } }';
  return JSON.stringify({ query: q, variables: { guild: guild, channel: room, limit: limit | 0 } });
}
// Discord text -> something the 3DS font can show.
function cleanChat(s) {
  return String(s || '')
    .replace(/<a?:([A-Za-z0-9_]+):\d+>/g, ':$1:')       // custom emoji
    .replace(/<@!?&?\d+>/g, '@user')                   // mentions
    .replace(/<#\d+>/g, '#channel')
    .replace(/[\uD800-\uDBFF][\uDC00-\uDFFF]/g, '*')    // emoji outside the font
    .replace(/[\u2600-\u27BF\uFE0F\u200D]/g, '')
    .replace(/\s+/g, ' ').trim();
}
function chatLines(text) {
  var d = JSON.parse(text);
  var mb = d && d.data && d.data.channel && d.data.channel.messageBunch;
  if (!mb || !mb.messages) return '';
  var msgs = mb.messages.slice().sort(function (a, b) { return a.createdAt - b.createdAt; });
  // The newest 60 (what the 3DS keeps): some rooms return 100 regardless of the
  // limit asked for, oldest first - keeping the first 60 showed chat ~25 min old.
  if (msgs.length > 60) msgs = msgs.slice(msgs.length - 60);
  return msgs.map(function (m) {
    var body = cleanChat(m.content);
    if (!body && m.attachments && m.attachments.length) body = '[attachment]';
    return esc(m.author ? m.author.name : '?') + '\t' + esc(body) + '\t' + (+m.createdAt || 0);
  }).join('\n') + '\n';
}


// ---- Reactions: spelunkr.tv's own tape key (port of the site's sn()) ----
function slugFile(e) { return e.replace(/\.[^.]+$/, '').replace(/[^A-Za-z0-9]+/g, '-').replace(/^-+|-+$/g, ''); }
function videoKey(item) {
  if (!item || !item.id) return '';
  if (!item.file) return item.id;
  var t = Math.max(1, Math.min(120, 200 - item.id.length - 1)), n = slugFile(item.file),
      r = item.file.lastIndexOf('/'), s = r >= 0 ? slugFile(item.file.slice(r + 1)) : '';
  if (s && n.length > t && n.lastIndexOf(s) >= t) {
    var i = n.slice(0, Math.max(0, t - s.length - 1)).replace(/-+$/, '');
    return item.id + '/' + (i ? i + '-' + s : s).slice(0, t);
  }
  return item.id + '/' + n.slice(0, t);
}

// SHA-256 (hex) - the site names each tape's reactions file by it.
function sha256hex(str) {
  var bytes = [], i, j;
  str = unescape(encodeURIComponent(str));
  for (i = 0; i < str.length; i++) bytes.push(str.charCodeAt(i));
  var K = [0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2];
  var H = [0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19];
  var l = bytes.length * 8;
  bytes.push(0x80);
  while (bytes.length % 64 !== 56) bytes.push(0);
  for (i = 7; i >= 0; i--) bytes.push(i >= 4 ? 0 : (l >>> (i * 8)) & 0xff);
  var w = new Array(64);
  function rotr(x, n) { return (x >>> n) | (x << (32 - n)); }
  for (i = 0; i < bytes.length; i += 64) {
    for (j = 0; j < 16; j++) w[j] = (bytes[i + j * 4] << 24) | (bytes[i + j * 4 + 1] << 16) | (bytes[i + j * 4 + 2] << 8) | bytes[i + j * 4 + 3];
    for (j = 16; j < 64; j++) {
      var s0 = rotr(w[j - 15], 7) ^ rotr(w[j - 15], 18) ^ (w[j - 15] >>> 3), s1 = rotr(w[j - 2], 17) ^ rotr(w[j - 2], 19) ^ (w[j - 2] >>> 10);
      w[j] = (w[j - 16] + s0 + w[j - 7] + s1) | 0;
    }
    var a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7];
    for (j = 0; j < 64; j++) {
      var t1 = (h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[j] + w[j]) | 0;
      var t2 = ((rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c))) | 0;
      h = g; g = f; f = e; e = (d + t1) | 0; d = c; c = b; b = a; a = (t1 + t2) | 0;
    }
    H[0] = (H[0] + a) | 0; H[1] = (H[1] + b) | 0; H[2] = (H[2] + c) | 0; H[3] = (H[3] + d) | 0;
    H[4] = (H[4] + e) | 0; H[5] = (H[5] + f) | 0; H[6] = (H[6] + g) | 0; H[7] = (H[7] + h) | 0;
  }
  var out = '';
  for (i = 0; i < 8; i++) out += ('00000000' + (H[i] >>> 0).toString(16)).slice(-8);
  return out;
}
function reactionsUrl(key, nowMs) {
  return 'https://data.spelunkr.tv/reactions/' + sha256hex(String(key)).slice(0, 32) + '.json?m=' + Math.floor(nowMs / 60000);
}
// The tape's reactions file -> "seconds<TAB>emoji" lines.
function tapeReactionLines(text, key) {
  var d = JSON.parse(text);
  if (!d || d.video_id !== key || !d.reactions) return '';
  return d.reactions.filter(function (a) { return a && typeof a[1] === 'number' && typeof a[2] === 'string'; })
    .map(function (a) { return a[1] + '\t' + esc(a[2]); }).join('\n') + '\n';
}
// Chat time stamp (ms) -> "h:mm" in the viewer's clock (offset from UTC in minutes).
function chatTime(ms, tzMin) { var d = new Date(ms + tzMin * 60000), h = d.getUTCHours(), m = d.getUTCMinutes(); return ((h % 12) || 12) + ':' + (m < 10 ? '0' : '') + m + (h < 12 ? 'a' : 'p'); }
