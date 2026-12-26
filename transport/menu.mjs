import { spawn, spawnSync } from "node:child_process";
import { readFile } from "node:fs/promises";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { prompt } from "./engine.mjs";
import {
    applyConfiguration, configurationStatus, listConfigurationBackups, planConfiguration,
    readConfiguration, restoreConfiguration,
} from "./admin.mjs";

const state = process.env.BADLICHT_STATE_DIR;
const launcher = process.env.BADLICHT_LAUNCHER;
const release = process.env.BADLICHT_RELEASE_DIR;
const unit = "badlicht.service";
const isTerminal = process.stdin.isTTY && process.stdout.isTTY;
const useColor = isTerminal && !process.env.NO_COLOR && process.env.TERM !== "dumb";
const accent = text => useColor ? `\x1b[1;36m${text}\x1b[0m` : text;
const labels = {
    connected: "verbunden", waiting: "wartet auf Gerät", unpaired: "noch nicht gekoppelt",
    disabled: "ausgeschaltet im Dienst",
};
const title = text => console.log(`\n${accent(text)}`);
const line = message => prompt(message).then(value => value.trim());
const confirmed = async message => /^(j|ja)$/i.test(await line(message + " [j/N] "));
let abortMenu = false;
let foreground;

function command(file, args) {
    return new Promise(resolve => {
        foreground = spawn(file, args, { stdio: "inherit" });
        foreground.once("error", () => { foreground = undefined; resolve(false); });
        foreground.once("close", code => { foreground = undefined; resolve(code === 0); });
    });
}

function systemctl(...args) {
    return spawnSync("systemctl", ["--user", ...args, unit], { encoding: "utf8", timeout: 5000 });
}

async function restartIfRunning(force = false) {
    if (!force && systemctl("is-active", "--quiet").status !== 0) {
        console.log("Gespeichert. Der Dienst bleibt gestoppt.");
        return;
    }
    const ok = await command("systemctl", ["--user", "restart", unit]);
    console.log(ok ? "Dienst neu gestartet. Die Geräte verbinden sich erneut." :
        "Der Dienst konnte nicht gestartet werden. Wähle im Menü Protokoll oder Sicherungen.");
}

async function choose(items, label, empty = "Keine Einträge vorhanden.") {
    if (!items.length) { console.log(empty); return; }
    for (const [index, item] of items.entries()) console.log(`  ${index + 1}  ${label(item)}`);
    const value = await line("Nummer wählen (Enter zurück)   ");
    if (value === "") return;
    const index = Number(value) - 1;
    if (!/^\d+$/.test(value) || !items[index]) throw new Error("Bitte eine Nummer aus der Liste wählen.");
    return items[index];
}

function showTargets(ids, names) {
    return ids.map(id => names.get(id) ?? id).join(", ") || "frei";
}

function asList(value) { return Array.isArray(value) ? value : value ? [value] : []; }

function targets(position, kind) {
    return position && !Array.isArray(position) && typeof position === "object" ?
        asList(position[kind]) : asList(position);
}

export function targetSelection(value, options, previous) {
    if (value === "") return previous;
    if (value === "-") return [];
    const seen = new Set();
    for (const entry of value.split(/[ ,]+/)) {
        const option = /^\d+$/.test(entry) ? options[Number(entry) - 1] : undefined;
        if (!option) throw new Error("Bitte Zielnummern aus der Liste eingeben.");
        if (seen.has(option.id)) throw new Error("Jede Lampe kann pro Aktion einmal zugeordnet werden.");
        seen.add(option.id);
    }
    return [...seen];
}

function labelTargets(position, names) {
    return `Drehen: ${showTargets(targets(position, "dim"), names)} · Drücken: ${showTargets(targets(position, "power"), names)}`;
}

async function chooseTargets(label, options, previous, names) {
    title(label);
    for (const [index, item] of options.entries()) {
        console.log(`  ${index + 1}  ${item.name}${item.enabled === false ? " (im Dienst deaktiviert)" : ""}`);
    }
    console.log(`  Bisher: ${showTargets(previous, names)}`);
    const input = await line("Zielnummern mit Leerzeichen · Enter behalten · - leert   ");
    return targetSelection(input, options, previous);
}

async function writeCandidate(raw, current, summary) {
    const plan = await planConfiguration(state, raw);
    if (plan.expectedRevision !== current.revision) {
        throw new Error("Die Einstellungen wurden in der Zwischenzeit geändert. Öffne das Menü erneut.");
    }
    if (!plan.changed) { console.log("Die Einstellungen sind bereits so gespeichert."); return false; }
    title("Vorschau");
    for (const entry of summary) console.log(`  ${entry}`);
    if (!await confirmed("Diese Einstellungen speichern?")) return false;
    await applyConfiguration(state, raw, current.revision);
    console.log("Gespeichert. Der vorherige Stand ist als Sicherung verfügbar.");
    return true;
}

async function programStatus() {
    title("Status und Geräte");
    const result = await configurationStatus(state);
    const health = result.runtime;
    const serviceLabels = { active: "läuft", inactive: "gestoppt", failed: "fehlgeschlagen", activating: "startet" };
    console.log(`Dienst   ${serviceLabels[result.service.state] ?? "Status nicht verfügbar"}`);
    console.log(`Daten    ${state}`);
    if (health?.stale || health?.fresh === false) console.log("Die Gerätemeldungen stammen aus einem älteren Stand.");
    if (!health?.devices?.length) console.log("Es liegt noch keine Statusmeldung vom Dienst vor.");
    for (const device of health?.devices ?? []) {
        console.log(`  ${device.name}  ·  ${device.kind === "wheel" ? "Dimmer" : "Licht/Schalter"}  ·  ${labels[device.status] ?? device.status}`);
    }
    if (!result.valid) {
        console.log("Die Einstellungen sind ungültig. Über Sicherungen kannst du einen früheren Stand laden.");
        return;
    }
    const { effective } = await readConfiguration(state);
    const names = new Map(effective.lamps.map(lamp => [lamp.id, lamp.name]));
    title("Radbelegung");
    for (const wheel of effective.wheels) {
        console.log(`  ${wheel.name}`);
        wheel.positions.forEach((position, index) => console.log(`    Platz ${index + 1}   ${labelTargets(position, names)}`));
    }
}

async function editWheel() {
    const current = await readConfiguration(state);
    const { raw, effective } = current;
    title("Dimmer und Radplatz");
    const wheel = await choose(effective.wheels, item => item.name);
    if (!wheel) return;
    const names = new Map(effective.lamps.map(lamp => [lamp.id, lamp.name]));
    const number = await choose([1, 2, 3], index => `Platz ${index} · ${labelTargets(wheel.positions[index - 1], names)}`);
    if (!number) return;
    const positions = structuredClone(wheel.positions);
    const previous = positions[number - 1];
    const lights = effective.lamps.filter(lamp => !lamp.onOffOnly);
    const dim = await chooseTargets("Drehen · dimmbare Lampen", lights, targets(previous, "dim"), names);
    const power = await chooseTargets("Drücken · Lampen und Steckdosen", effective.lamps, targets(previous, "power"), names);
    if (JSON.stringify(dim) === JSON.stringify(targets(previous, "dim")) &&
        JSON.stringify(power) === JSON.stringify(targets(previous, "power"))) {
        console.log("Die Belegung bleibt unverändert.");
        return;
    }
    positions[number - 1] = dim.length || power.length ? { dim: dim.length ? dim : null, power: power.length ? power : null } : null;
    const next = structuredClone(raw);
    const replacement = { id: wheel.id, name: wheel.name, positions };
    const index = (next.wheels ??= []).findIndex(item => item.id === wheel.id);
    if (index >= 0) next.wheels[index] = replacement;
    else next.wheels.push(replacement);
    if (await writeCandidate(next, current, [`${wheel.name} · Platz ${number}`, labelTargets(positions[number - 1], names)])) {
        await restartIfRunning();
    }
}

function suggestedId(name) {
    return name.toLowerCase().replaceAll("ß", "ss").normalize("NFKD").replace(/\p{Mark}+/gu, "")
        .replace(/[^a-z0-9]+/g, "-").replace(/^[^a-z]+|-+$/g, "").slice(0, 40);
}

async function newId(name) {
    const guess = suggestedId(name);
    return await line(`Geräte-ID aus Kleinbuchstaben, Zahlen und Bindestrichen${guess ? " [" + guess + "]" : ""}   `) || guess;
}

async function pairMatter() {
    title("Matter-Gerät koppeln");
    const current = await readConfiguration(state);
    if (await confirmed("Ein neues Gerät in die Liste aufnehmen?")) {
        const kind = await choose(["Rad-Dimmer", "Dimmbare Lampe", "Ein/Aus-Steckdose"], value => value);
        if (!kind) return;
        const name = await line("Anzeigename (Enter zurück)   ");
        if (!name) return;
        const id = await newId(name);
        const next = structuredClone(current.raw);
        if (kind === "Rad-Dimmer") (next.wheels ??= []).push({ id, name, positions: [null, null, null] });
        else (next.lamps ??= []).push({ id, name, enabled: false, ...(kind === "Ein/Aus-Steckdose" ? { onOffOnly: true } : {}) });
        if (!await writeCandidate(next, current, [`${name} als ${kind} aufnehmen`, "Neue Lampen bleiben in der Steuerung deaktiviert, bis du sie freigibst."])) return;
        await runPairing(id);
    } else {
        const role = await choose(current.effective.roles, item => `${item.name}  [${item.id}]`);
        if (role) await runPairing(role.id);
    }
}

async function runPairing(id) {
    console.log("Für die Matter-Kopplung pausiert der Pi-Dienst kurz. Öffne den Kopplungsmodus am Gerät erst bei der Code-Abfrage.");
    if (!await confirmed("Kopplung starten?")) return;
    if (!await command(launcher, ["paaren", id])) {
        console.log("Kopplung fehlgeschlagen oder abgebrochen. Der gespeicherte Eintrag bleibt für einen neuen Versuch erhalten.");
    }
}

async function manageLights() {
    title("Lampen und Steckdosen freigeben");
    const current = await readConfiguration(state);
    const selected = await choose(current.raw.lamps ?? [], item => `${item.name}  ·  ${item.enabled ? "freigegeben" : "deaktiviert"}`,
        "Weitere Geräte kannst du über Matter-Kopplung oder TRÅDFRI hinzufügen.");
    if (!selected) return;
    const next = structuredClone(current.raw);
    next.lamps.find(item => item.id === selected.id).enabled = !selected.enabled;
    if (await writeCandidate(next, current, [`${selected.name} ${selected.enabled ? "für die Steuerung deaktivieren" : "für die Steuerung freigeben"}`])) {
        await restartIfRunning();
    }
}

const gatewayProgram = fileURLToPath(new URL("./tradfri-setup.mjs", import.meta.url));

async function gatewayMenu() {
    title("TRÅDFRI-Gateway");
    const option = await choose(["Gateway einmalig freigeben", "Geräte anzeigen und übernehmen"], value => value);
    if (!option) return;
    if (option.startsWith("Gateway")) {
        const host = await line("Lokale Gateway-Adresse (Enter zurück)   ");
        if (host) await command(process.execPath, [gatewayProgram, "einrichten", host]);
        return;
    }
    const listing = spawnSync(process.execPath, [gatewayProgram, "liste"], {
        encoding: "utf8", timeout: 35000, maxBuffer: 128 * 1024,
    });
    if (listing.status !== 0) {
        console.log("Das Gateway ist nicht eingerichtet oder konnte nicht erreicht werden.");
        return;
    }
    const current = await readConfiguration(state);
    const known = new Set(current.effective.lamps.map(item => item.gatewayId));
    const entries = [];
    for (const row of listing.stdout.split("\n")) {
        const [id, name, type, capability, status] = row.split("\t");
        if (/^\d+$/.test(id) && name && type && status) {
            entries.push({ id: Number(id), name, type, capability, status });
        }
    }
    for (const entry of entries.filter(item => known.has(item.id))) console.log(`  ✓  ${entry.name} · bereits eingerichtet`);
    const selected = await choose(entries.filter(item => !known.has(item.id)),
        item => `${item.name} · ${item.type} · ${item.status}`, "Keine neuen Lampen oder Steckdosen.");
    if (!selected) return;
    const id = await newId(selected.name);
    const next = structuredClone(current.raw);
    (next.lamps ??= []).push({
        id, name: selected.name, gatewayId: selected.id, enabled: false,
        ...(selected.type === "Steckdose" ? { onOffOnly: true } : {}),
    });
    await writeCandidate(next, current, [`${selected.name} hinzufügen · danach unter „Lampen und Steckdosen“ freigeben`]);
}

async function backups() {
    title("Sicherungen der Einstellungen");
    const current = await configurationStatus(state);
    const items = await listConfigurationBackups(state);
    const backup = await choose(items, item => `${item.createdAt ?? item.savedAt ?? ""}  ${item.revision.slice(0, 12)}`);
    if (!backup || !await confirmed("Diese Konfiguration wiederherstellen und die aktuelle vorher sichern?")) return;
    await restoreConfiguration(state, backup.revision, current.revision);
    await restartIfRunning();
}

async function logs() {
    title("Letzte Gerätemeldungen");
    const text = await readFile(join(state, "badlicht-live.log"), "utf8").catch(() => "");
    if (text) console.log(text.trim().split("\n").slice(-22).join("\n"));
    else console.log("Es liegen noch keine Gerätemeldungen vor.");
}

const sections = [
    ["Status und Geräte", programStatus],
    ["Radplätze belegen", editWheel],
    ["Matter-Gerät koppeln", pairMatter],
    ["Lampen und Steckdosen freigeben", manageLights],
    ["TRÅDFRI-Gateway und Geräte", gatewayMenu],
    ["Sicherungen wiederherstellen", backups],
    ["Letzte Gerätemeldungen", logs],
    ["Dienst neu starten", async () => { if (await confirmed("Badlicht jetzt neu starten?")) await restartIfRunning(true); }],
];

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
    if (!isTerminal || !state || !launcher || !release) {
        console.error("Die Verwaltung braucht ein interaktives Terminal. Auf dem Pi: lighthome");
        process.exitCode = 2;
    } else {
        const interrupt = () => {
            if (foreground) foreground.kill("SIGINT");
            else abortMenu = true;
        };
        process.on("SIGINT", interrupt);
        while (!abortMenu) {
            title("LightHome  ›  Verwaltung");
            for (const [index, [name]] of sections.entries()) console.log(`  ${index + 1}  ${name}`);
            console.log("  q  Beenden");
            try {
                const input = await line("\nAktion auswählen   ");
                if (input === "q" || abortMenu) break;
                const selected = /^\d+$/.test(input) ? sections[Number(input) - 1] : undefined;
                if (selected) await selected[1]();
                else console.log("Bitte 1 bis 8 oder q eingeben.");
            } catch (error) {
                if (/Eingabe abgebrochen/.test(error.message)) break;
                console.error(`Hinweis: ${error.message}`);
            }
        }
        process.off("SIGINT", interrupt);
        process.stdin.pause();
        process.exit(0);
    }
}
