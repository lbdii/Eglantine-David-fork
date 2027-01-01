// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

import { DurableObject } from "cloudflare:workers";

const LETTERS = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
const VERSION = 1;
const MOST_FRIENDS = 60;
const MOST_LISTED = 100;
const ASK_DAYS = 30;

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (url.pathname === "/statut") {
      return status(request, env);
    }
    if (url.pathname !== "/v1") {
      return new Response("Eglantine\n");
    }
    if (request.headers.get("Upgrade") !== "websocket") {
      return new Response("websocket\n", { status: 426 });
    }
    return env.HUB.get(env.HUB.idFromName("hub")).fetch(request);
  },
};

/** The numbers, for the owner of the server. The password is the secret STATUT; without one there is
 *  no such page. */
async function status(request, env) {
  if (typeof env.STATUT !== "string" || env.STATUT.length < 8) {
    return new Response("Eglantine\n");
  }
  const digest = (value) => crypto.subtle.digest("SHA-256", new TextEncoder().encode(value));
  let given = "";
  try {
    const [scheme, code] = (request.headers.get("Authorization") ?? "").split(" ");
    const pair = scheme === "Basic" ? atob(code) : "";
    const bytes = Uint8Array.from(pair, (letter) => letter.charCodeAt(0));
    given = new TextDecoder().decode(bytes).replace(/^[^:]*:/, "");
  } catch {
    // Not a password at all.
  }
  if (!crypto.subtle.timingSafeEqual(await digest(given), await digest(env.STATUT))) {
    return new Response("Mot de passe demandé.\n", {
      status: 401,
      headers: {
        "WWW-Authenticate": 'Basic realm="Eglantine", charset="UTF-8"',
        "Content-Type": "text/plain; charset=utf-8",
      },
    });
  }
  return new Response(page(await env.HUB.get(env.HUB.idFromName("hub")).numbers()), {
    headers: {
      "Content-Type": "text/html; charset=utf-8",
      "Cache-Control": "no-store",
      "Content-Security-Policy": "default-src 'none'; style-src 'unsafe-inline'",
      "X-Robots-Tag": "noindex",
    },
  });
}

const FREE = 100_000; // Connections a day on the free plan
const html = (value) =>
  String(value).replace(/[&<>"']/g, (letter) => `&#${letter.charCodeAt(0)};`);
const count = (value) => value.toLocaleString("fr-FR");

function page({ now, days, games }) {
  const box = (value, name) => `<div><b>${count(value)}</b>${name}</div>`;
  const today = days[0];
  return `<!doctype html><html lang="fr"><meta charset="utf-8">
<meta name="viewport" content="width=device-width"><meta http-equiv="refresh" content="60">
<title>Salons d'Eglantine</title>
<style>
body{margin:0 auto;padding:24px;max-width:760px;background:#2e0712;color:#ffe8e4;font:16px/1.5 system-ui}
h1{font-size:26px}h2{font-size:18px;margin-top:32px}
.now{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:12px}
.now div{background:#5e0f24;border-radius:16px;padding:14px 18px}.now b{display:block;font-size:32px}
table{width:100%;border-collapse:collapse}td,th{padding:7px 8px;text-align:right;border-bottom:1px solid #5e0f24}
td:first-child,th:first-child{text-align:left}p{color:#e2b3b0;font-size:14px}.wide{overflow-x:auto}
</style>
<h1>Salons d'Eglantine</h1>
<div class="now">${box(now.players, "connectés")}${box(now.rooms, "salons ouverts")}${box(
    now.shares, "parties partagées")}${box(now.together, "joueurs ensemble")}</div>
<h2>Jeux en cours</h2>${
    games.length
      ? `<table>${games.map(([title, n]) => `<tr><td>${html(title)}<td>${count(n)}`).join("")}</table>`
      : "<p>Aucun pour l'instant.</p>"
  }
<h2>Par jour</h2><div class="wide"><table><tr><th>Jour<th>Connexions<th>Maximum en même temps<th>Salons<th>Partages<th>Arrivées${days
    .map(
      (d) =>
        `<tr><td>${html(d.day)}<td>${count(d.lines)}<td>${count(d.peak)}<td>${count(d.rooms)}<td>${count(d.shares)}<td>${count(d.joins)}`,
    )
    .join("")}</table></div>
<p>Connexions d'aujourd'hui : ${count(today.lines)} sur les ${count(FREE)} de l'offre gratuite, remise à zéro à minuit UTC.
Les messages comptent aussi, vingt fois moins : le vrai total est dans le tableau de bord de Cloudflare.</p>
<p>Des nombres seulement : ni pseudo, ni adresse. La page se met à jour chaque minute.</p></html>`;
}

/** What comes in is never trusted: each piece is cut to what it should be. */
const text = (value, most) =>
  typeof value === "string"
    ? value.replace(/[\p{C}\p{Zl}\p{Zp}]/gu, "").trim().slice(0, most)
    : "";
const whole = (value, low, high) =>
  Number.isInteger(value) && value >= low && value <= high ? value : null;
const clean = (code) =>
  text(code, 40).toUpperCase().replace(/[\s-]/g, "").replace(/O/g, "0").replace(/[IL]/g, "1");
const isId = (value) => typeof value === "string" && /^[0-9A-HJKMNP-TV-Z]{12}$/.test(value);
const isGame = (value) => typeof value === "string" && /^[0-9A-F]{16}$/.test(value);

function letters(bytes, count) {
  let out = "";
  for (let i = 0; i < count; i++) out += LETTERS[bytes[i] & 31];
  return out;
}

function endpoint(value) {
  if (!value || typeof value !== "object") return null;
  const port = whole(value.port, 1, 65535);
  const ip = typeof value.ip === "string" ? value.ip : "";
  const parts = ip.split(".").map(Number);
  if (port === null || !/^\d{1,3}(\.\d{1,3}){3}$/.test(ip) || parts.some((p) => p > 255)) return null;
  return { ip, port };
}
/** The internet's IPv6 addresses all start with 2 or 3. */
function endpointSix(value, test) {
  if (!value || typeof value !== "object") return null;
  const port = whole(value.port, 1, 65535);
  const ip = typeof value.ip === "string" ? value.ip.toLowerCase() : "";
  if (port === null || ip.length > 39 || !/^[0-9a-f:]+$/.test(ip)) return null;
  if (!(test && ip === "::1")) {
    if (!/^[23][0-9a-f]{3}:/.test(ip) || ip.startsWith("2002:")) return null;
    const parts = ip.split("::");
    const groups = ip.split(":").filter((part) => part !== "");
    if (ip.includes(":::") || parts.length > 2 || groups.some((part) => part.length > 4)) return null;
    if (parts.length === 1 ? groups.length !== 8 : groups.length > 7) return null;
  }
  return { ip, port };
}
const isHome = (ip) => /^(10\.|192\.168\.|172\.(1[6-9]|2\d|3[01])\.|169\.254\.|100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.|192\.0\.2\.)/.test(ip);
const isNowhere = (ip) => /^(0|127|22[4-9]|2[3-5]\d)\./.test(ip);

export class Hub extends DurableObject {
  constructor(ctx, env) {
    super(ctx, env);
    this.ctx.setWebSocketAutoResponse(new WebSocketRequestResponsePair("ping", "pong"));
    this.ctx.storage.sql.exec(
      `CREATE TABLE IF NOT EXISTS asks (
         to_id TEXT, from_id TEXT, name TEXT, at INTEGER, PRIMARY KEY (to_id, from_id))`,
    );
    this.ctx.storage.sql.exec(
      `CREATE TABLE IF NOT EXISTS days (day TEXT PRIMARY KEY, lines INTEGER, peak INTEGER,
         rooms INTEGER, shares INTEGER, joins INTEGER)`,
    );
    this.pace = new Map(); // By line: what it has said lately
    this.counted = null; // Not written yet
    this.asking = { left: 200, at: Date.now() };
  }

  /** One more for today. Written together every 5 s: the free plan has a daily number of writes, and
   *  without any left the whole server stops. */
  note(what) {
    if (!this.counted) {
      this.counted = { lines: 0, peak: 0, rooms: 0, shares: 0, joins: 0 };
      setTimeout(() => this.keep(), 5000);
    }
    if (what === "lines") this.counted.peak = Math.max(this.counted.peak, this.all().length);
    this.counted[what]++;
  }
  keep() {
    const n = this.counted;
    this.counted = null;
    if (!n) return;
    this.ctx.storage.sql.exec(
      `INSERT INTO days (day, lines, peak, rooms, shares, joins) VALUES (?, ?, ?, ?, ?, ?)
         ON CONFLICT (day) DO UPDATE SET lines = lines + excluded.lines,
           peak = MAX(peak, excluded.peak), rooms = rooms + excluded.rooms,
           shares = shares + excluded.shares, joins = joins + excluded.joins`,
      new Date().toISOString().slice(0, 10), n.lines, n.peak, n.rooms, n.shares, n.joins,
    );
  }

  /** For the page of the numbers: nothing that tells who. */
  numbers() {
    this.keep();
    const all = this.all().map((each) => each.me);
    const hosts = all.filter((me) => me.room);
    const games = new Map();
    for (const { game } of all) {
      if (game) games.set(game.title || "?", (games.get(game.title || "?") ?? 0) + 1);
    }
    const today = new Date().toISOString().slice(0, 10);
    const days = this.ctx.storage.sql.exec("SELECT * FROM days ORDER BY day DESC LIMIT 30").toArray();
    if (days[0]?.day !== today) {
      days.unshift({ day: today, lines: 0, peak: all.length, rooms: 0, shares: 0, joins: 0 });
    }
    return {
      now: {
        players: all.length,
        rooms: hosts.filter((me) => me.room.kind === "room").length,
        shares: hosts.filter((me) => me.room.kind === "share").length,
        together: hosts.reduce((sum, me) => sum + (me.room.players > 1 ? me.room.players : 0), 0),
      },
      games: [...games].sort((a, b) => b[1] - a[1]).slice(0, 20),
      days,
    };
  }

  async fetch() {
    const [client, server] = Object.values(new WebSocketPair());
    this.ctx.acceptWebSocket(server);
    return new Response(null, { status: 101, webSocket: client });
  }

  // Everything known of a player is kept on their line, and goes with it.
  all() {
    return this.ctx.getWebSockets().flatMap((ws) => {
      const me = ws.deserializeAttachment();
      return me ? [{ ws, me }] : [];
    });
  }
  find(id) {
    return this.all().find((each) => each.me.id === id);
  }
  send(ws, message) {
    try {
      ws.send(JSON.stringify(message));
    } catch {
      // Gone: its close is on the way.
    }
  }
  fail(ws, why, to) {
    this.send(ws, { type: "error", why, to });
  }

  /** 30 in a row, then 2 a second. */
  tooFast(ws) {
    const now = Date.now();
    const pace = this.pace.get(ws) ?? { left: 30, at: now };
    pace.left = Math.min(30, pace.left + ((now - pace.at) / 1000) * 2) - 1;
    pace.at = now;
    this.pace.set(ws, pace);
    return pace.left < 0;
  }

  async webSocketMessage(ws, raw) {
    if (typeof raw !== "string" || raw.length > 4096 || this.tooFast(ws)) {
      ws.close(1008, "slow");
      return;
    }
    let message;
    try {
      message = JSON.parse(raw);
    } catch {
      return;
    }
    if (!message || typeof message !== "object") return;
    const me = ws.deserializeAttachment();
    if (message.type === "hello") return this.hello(ws, message);
    if (!me) return this.fail(ws, "hello");
    switch (message.type) {
      case "state":
        return this.state(ws, me, message);
      case "friends":
        return this.friends(ws, me, message);
      case "ask":
        return this.ask(ws, me, message);
      case "answer":
        return this.answer(ws, me, message);
      case "open":
        return this.open(ws, me, message);
      case "close":
        return this.shut(ws, me);
      case "list":
        return this.list(ws, me);
      case "knock":
        return this.knock(ws, me, message);
      case "invite":
        return this.invite(ws, me, message);
    }
  }

  async webSocketClose(ws) {
    this.gone(ws);
  }
  async webSocketError(ws) {
    this.gone(ws);
  }
  gone(ws) {
    this.pace.delete(ws);
    const me = ws.deserializeAttachment();
    if (!me) return;
    ws.serializeAttachment(null);
    if (!this.find(me.id)) this.tellFriends(me, false);
  }

  /** The key stays between a player and the server; its digest is the code given to the friends. */
  async hello(ws, message) {
    if (message.v !== VERSION) return this.fail(ws, "version");
    if (ws.deserializeAttachment()) return;
    const key = text(message.key, 64);
    if (!/^[0-9a-f]{32}$/.test(key)) return this.fail(ws, "key");
    const digest = new Uint8Array(await crypto.subtle.digest("SHA-256", new TextEncoder().encode(key)));
    const id = letters(digest, 12);
    for (const old of this.all()) {
      if (old.me.id === id) {
        old.ws.serializeAttachment(null);
        old.ws.close(4000, "elsewhere");
      }
    }
    const me = {
      id,
      name: text(message.name, 20) || "?",
      game: null,
      friends: this.ids(message.friends),
      room: null,
    };
    ws.serializeAttachment(me);
    this.note("lines");
    this.send(ws, { type: "welcome", id, friends: this.seen(me) });
    this.tellFriends(me, true);
    this.ctx.storage.sql.exec("DELETE FROM asks WHERE at < ?", Date.now() - ASK_DAYS * 86400_000);
    for (const row of this.ctx.storage.sql.exec("SELECT from_id, name FROM asks WHERE to_id = ?", id)) {
      this.send(ws, { type: "asked", id: row.from_id, name: row.name });
    }
  }

  ids(list) {
    return Array.isArray(list) ? [...new Set(list.filter(isId))].slice(0, MOST_FRIENDS) : [];
  }

  /** What a friend sees. Only between two players who both have the other as a friend. */
  shown(me) {
    return {
      id: me.id,
      name: me.name,
      online: true,
      game: me.game,
      room: me.room ? { kind: me.room.kind, players: me.room.players, most: me.room.most } : null,
    };
  }
  seen(me) {
    return this.all()
      .filter((each) => me.friends.includes(each.me.id) && each.me.friends.includes(me.id))
      .map((each) => this.shown(each.me));
  }
  tellFriends(me, online) {
    const what = online ? this.shown(me) : { id: me.id, online: false };
    for (const each of this.all()) {
      if (each.me.friends.includes(me.id) && me.friends.includes(each.me.id)) {
        this.send(each.ws, { type: "friend", friend: what });
      }
    }
  }

  game(value) {
    return value && isGame(value.id) ? { id: value.id, title: text(value.title, 60) } : null;
  }

  state(ws, me, message) {
    me.name = text(message.name, 20) || me.name;
    me.game = this.game(message.game);
    if (me.room) {
      me.room.players = whole(message.players, 1, 16) ?? me.room.players;
      me.room.game = me.game ?? me.room.game;
      me.room.at = endpoint(message.at) ?? me.room.at;
      me.room.six = endpointSix(message.six, this.env.LOCAL_TEST) ?? me.room.six ?? null;
    }
    ws.serializeAttachment(me);
    this.tellFriends(me, true);
  }

  friends(ws, me, message) {
    const before = me.friends;
    me.friends = this.ids(message.friends);
    ws.serializeAttachment(me);
    // Those put out see this player leave.
    for (const id of before.filter((each) => !me.friends.includes(each))) {
      const other = this.find(id);
      if (other?.me.friends.includes(me.id)) {
        this.send(other.ws, { type: "friend", friend: { id: me.id, online: false } });
      }
    }
    this.send(ws, { type: "seen", friends: this.seen(me) });
    this.tellFriends(me, true);
  }

  ask(ws, me, message) {
    const to = clean(message.to);
    if (!isId(to) || to === me.id) return this.fail(ws, "nobody", "ask");
    const waiting = this.ctx.storage.sql
      .exec("SELECT COUNT(*) AS n FROM asks WHERE from_id = ?", me.id)
      .one().n;
    if (waiting >= 20) return this.fail(ws, "many", "ask");
    const other = this.find(to);
    if (other?.me.friends.includes(me.id)) return; // They had said yes already.
    // Each is written: for all the players together, 200 at once, then one every 4 s.
    const now = Date.now();
    this.asking.left = Math.min(200, this.asking.left + (now - this.asking.at) / 4000) - 1;
    this.asking.at = now;
    if (this.asking.left < 0) return this.fail(ws, "many", "ask");
    this.ctx.storage.sql.exec(
      "INSERT OR REPLACE INTO asks (to_id, from_id, name, at) VALUES (?, ?, ?, ?)",
      to, me.id, me.name, Date.now(),
    );
    if (other) this.send(other.ws, { type: "asked", id: me.id, name: me.name });
  }

  answer(ws, me, message) {
    if (!isId(message.id)) return;
    this.ctx.storage.sql.exec("DELETE FROM asks WHERE to_id = ? AND from_id = ?", me.id, message.id);
  }

  open(ws, me, message) {
    const at = endpoint(message.at);
    const kind = message.kind === "share" ? "share" : "room";
    // The same code again for a host whose line was cut.
    let code = clean(message.code);
    const taken = (wanted) =>
      this.all().some((each) => each.me.room?.code === wanted && each.me.id !== me.id);
    while (!/^[0-9A-HJKMNP-TV-Z]{8}$/.test(code) || taken(code)) {
      code = letters(crypto.getRandomValues(new Uint8Array(8)), 8);
    }
    me.game = this.game(message.game) ?? me.game;
    if (!me.room) this.note(kind === "share" ? "shares" : "rooms");
    me.room = {
      code,
      kind,
      open: message.public === true,
      at,
      six: endpointSix(message.six, this.env.LOCAL_TEST),
      home: Array.isArray(message.home)
        ? message.home.filter((ip) => endpoint({ ip, port: 1 }) && isHome(ip)).slice(0, 4)
        : [],
      port: whole(message.port, 1025, 65535) ?? 24872,
      word: /^[0-9a-f]{6,32}$/.test(message.word) ? message.word : "",
      players: whole(message.players, 1, 16) ?? 1,
      most: whole(message.most, 2, 16) ?? 4,
      game: me.game,
    };
    ws.serializeAttachment(me);
    this.send(ws, { type: "opened", code });
    this.tellFriends(me, true);
  }

  shut(ws, me) {
    if (!me.room) return;
    me.room = null;
    ws.serializeAttachment(me);
    this.tellFriends(me, true);
  }

  list(ws, me) {
    const rooms = this.all()
      .filter((each) => each.me.room?.open && each.me.id !== me.id)
      .slice(0, MOST_LISTED)
      .map(({ me: host }) => ({
        host: host.id,
        name: host.name,
        kind: host.room.kind,
        game: host.room.game,
        players: host.room.players,
        most: host.room.most,
      }));
    this.send(ws, { type: "rooms", rooms });
  }

  /** The way to a room: by its code, by a friend, or from the list. Both sides learn where the other
   *  is and send towards it, which opens their routers. */
  knock(ws, me, message) {
    const code = clean(message.code);
    const target = this.all().find(({ me: host }) => {
      if (!host.room || host.id === me.id) return false;
      if (message.host !== undefined) {
        if (host.id !== message.host) return false;
        const friends = host.friends.includes(me.id) && me.friends.includes(host.id);
        return host.room.open || friends;
      }
      return host.room.code === code;
    });
    if (!target) return this.fail(ws, "nobody", "knock");
    const { room } = target.me;
    if (room.players >= room.most) return this.fail(ws, "full", "knock");
    this.note("joins");
    const mine = endpoint(message.at);
    const six = endpointSix(message.six, this.env.LOCAL_TEST);
    const known = mine && (this.env.LOCAL_TEST || (!isHome(mine.ip) && !isNowhere(mine.ip)));
    if (known || (six && room.six)) {
      this.send(target.ws, {
        type: "knock",
        ...(known ? { at: mine } : {}),
        ...(six && room.six ? { six } : {}),
      });
    }
    this.send(ws, {
      type: "way",
      kind: room.kind,
      at: room.at,
      six: six ? (room.six ?? null) : null,
      home: room.at && mine && room.at.ip === mine.ip ? room.home : [], // Same home only
      port: room.port,
      word: room.word,
      host: target.me.id,
      name: target.me.name,
    });
  }

  invite(ws, me, message) {
    const other = isId(message.id) ? this.find(message.id) : null;
    if (!me.room || !other || !other.me.friends.includes(me.id) || !me.friends.includes(other.me.id)) {
      return this.fail(ws, "nobody", "invite");
    }
    this.send(other.ws, {
      type: "invited",
      id: me.id,
      name: me.name,
      kind: me.room.kind,
      game: me.room.game,
    });
  }
}
