// Prüft die Weboberfläche gegen die Attrappe (tools/fake_device.py): Bedienelemente schicken die richtigen
// Anfragen, Anzeigen stimmen, und fremde WLAN-Namen können kein HTML einschleusen.
//   NODE_PATH=<ordner>/node_modules node tools/test_web_ui.js http://127.0.0.1:18081
const {JSDOM, VirtualConsole} = require("jsdom");
const assert = require("assert");

const base = process.argv[2];
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

async function main() {
  const html = await (await fetch(base + "/")).text();
  const requests = [];
  const errors = [];

  const virtualConsole = new VirtualConsole();
  virtualConsole.on("jsdomError", error => errors.push(String(error)));
  virtualConsole.on("error", (...args) => errors.push(args.join(" ")));

  const dom = new JSDOM(html, {
    url: base + "/",
    runScripts: "dangerously",
    pretendToBeVisual: true,
    virtualConsole,
    beforeParse(window) {
      // jsdom bringt kein fetch mit; echte Anfragen an die Attrappe, zusätzlich mitschreiben.
      window.fetch = (path, options = {}) => {
        if (options.method === "POST") requests.push({path, body: JSON.parse(options.body)});
        return fetch(base + path, options);
      };
      window.HTMLCanvasElement.prototype.getContext = () => new Proxy({}, {get: () => () => {}, set: () => true});
      window.confirm = () => true;
      window.prompt = () => "Mein Klang";
    },
  });
  const {document, Event} = dom.window;
  const $ = id => document.getElementById(id);
  const fire = (element, type) => element.dispatchEvent(new Event(type, {bubbles: true}));
  const last = path => requests.filter(r => r.path === path).pop();

  await sleep(600);

  // Anzeige aus Gerätezustand
  assert.strictEqual($("title").textContent, "Küche");
  assert.strictEqual($("streamPill").textContent, "Spielt");
  assert.strictEqual($("volume").value, "60");
  assert.strictEqual($("eq0").value, "4");
  assert.strictEqual($("sFormat").textContent, "48 kHz · 16 Bit (max 24)");
  assert.strictEqual($("wMode").textContent, "Heimnetz");
  assert.ok(!$("apWarn").hidden, "Warnung beim Standard-Passwort fehlt");
  assert.strictEqual($("eqBands").children.length, 10);

  // Lautstärke nimmt die Route ohne Passwort
  $("volume").value = "42";
  fire($("volume"), "input");
  await sleep(250);
  assert.strictEqual(last("/api/volume").body.volume, 0.42);

  // Stumm
  $("mute").click();
  await sleep(100);
  assert.strictEqual(last("/api/volume").body.muted, true);

  // EQ-Band
  $("eq3").value = "5.5";
  fire($("eq3"), "input");
  await sleep(250);
  assert.strictEqual(last("/api/config").body.eq.bands[3], 5.5);
  assert.strictEqual($("eqPreset").value, "", "Eigene Kurve muss als solche angezeigt werden");

  // Voreinstellung
  $("eqPreset").value = "Bass";
  fire($("eqPreset"), "change");
  await sleep(250);
  assert.deepStrictEqual(last("/api/config").body.eq.bands, [6, 5, 4, 1, 0, 0, 0, 0, 0, 0]);

  // Eigene Voreinstellung (Kurve muss sich von "Bass" unterscheiden, sonst zeigt die Liste zu Recht "Bass")
  $("eq9").value = "3";
  fire($("eq9"), "input");
  await sleep(250);
  $("eqSave").click();
  await sleep(250);
  const presets = last("/api/config").body.eqPresets;
  assert.ok(presets.some(p => p.name === "Mein Klang"), "Voreinstellung nicht gespeichert");
  assert.ok([...$("eqPreset").options].some(o => o.value === "Mein Klang"), "Voreinstellung fehlt in der Liste");
  assert.strictEqual($("eqPreset").value, "Mein Klang");

  // WLAN-Suche zeigt fremde Namen nur als Text
  $("scan").click();
  await sleep(2500);
  assert.ok($("scanResults").textContent.includes("Nachbar <b>WLAN</b>"), "SSID nicht angezeigt");
  assert.strictEqual($("scanResults").querySelector("b"), null, "SSID wurde als HTML ausgewertet");

  // Antippen eines Netzes füllt das Formular
  $("scanResults").querySelectorAll("button")[1].click();
  assert.strictEqual($("newSsid").value, "Nachbar <b>WLAN</b>");

  // Netz hinzufügen
  $("newSsid").value = "Handy";
  $("newPass").value = "geheim1234";
  fire($("addNetwork"), "submit");
  await sleep(300);
  assert.deepStrictEqual(last("/api/wifi/add").body, {ssid: "Handy", password: "geheim1234"});
  assert.strictEqual($("newPass").value, "", "Passwortfeld muss geleert werden");
  assert.ok($("savedNetworks").textContent.includes("Handy"));

  // Zu kurzes Hotspot-Passwort darf nicht rausgehen
  const before = requests.length;
  $("apPass").value = "kurz";
  $("apApply").click();
  await sleep(150);
  assert.strictEqual(requests.length, before, "Zu kurzes Passwort wurde gesendet");
  assert.ok($("toast").classList.contains("err"));
  $("apPass").value = "langesPasswort";
  $("apApply").click();
  await sleep(250);
  assert.strictEqual(last("/api/config").body.wifi.apPassword, "langesPasswort");

  // Latenz
  $("latency").value = "150";
  fire($("latency"), "input");
  await sleep(500);
  assert.strictEqual(last("/api/config").body.latencyMs, 150);
  // Der Regler bedeutet "genau dieser Wert" und schaltet deshalb die Automatik ab.
  assert.strictEqual(last("/api/config").body.autoLatency, false);
  assert.strictEqual($("autoLatency").checked, false);
  $("autoLatency").checked = true;
  fire($("autoLatency"), "change");
  await sleep(100);
  assert.strictEqual(last("/api/config").body.autoLatency, true);

  // Raumklang: Schalter und Raum-Regler gehen als eigene Felder an das Gerät
  assert.strictEqual($("surround").checked, false);
  $("surround").checked = true;
  fire($("surround"), "change");
  await sleep(100);
  assert.strictEqual(last("/api/config").body.surround, true);
  $("surroundRoom").value = 60;
  fire($("surroundRoom"), "input");
  await sleep(500);
  assert.strictEqual(last("/api/config").body.surroundRoom, 0.6);
  assert.strictEqual($("surroundRoomValue").textContent, "60 %");
  assert.ok($("sLoad").textContent.includes("33 %"), "Audio-Last fehlt: " + $("sLoad").textContent);
  assert.strictEqual($("sLink").textContent, "mittel · groß");
  assert.strictEqual($("sBattery").textContent, "61 % · 3,87 V");
  assert.strictEqual($("sPower").textContent, "aktiv · 240 MHz");
  $("sleepNoLinkMin").value = "10";
  fire($("sleepNoLinkMin"), "change");
  await sleep(100);
  assert.strictEqual(last("/api/config").body.sleepNoLinkMin, 10);
  assert.ok($("sFormat").textContent.includes("(max 24)"), "Format: " + $("sFormat").textContent);
  // Priorität und Bit-Obergrenze gehen als Zahlen ans Gerät
  $("linkPriority").value = "2";
  fire($("linkPriority"), "change");
  await sleep(100);
  assert.strictEqual(last("/api/config").body.linkPriority, 2);
  $("maxBits").value = "24";
  fire($("maxBits"), "change");
  await sleep(100);
  assert.strictEqual(last("/api/config").body.maxBits, 24);

  // Testton
  $("tone").click();
  await sleep(100);
  assert.ok(last("/api/test-tone"), "Testton nicht ausgelöst");

  assert.deepStrictEqual(errors, [], "JavaScript-Fehler auf der Seite");
  console.log("Weboberfläche: alle Prüfungen bestanden");
  dom.window.close();
}

main().catch(error => {
  console.error(error);
  process.exit(1);
});
