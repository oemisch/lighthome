import { readFileSync } from "node:fs";
import { homedir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline/promises";
import { setTimeout as sleep } from "node:timers/promises";
import { pathToFileURL } from "node:url";
import { isDeepStrictEqual } from "node:util";
import { administer } from "../admin.mjs";

function check(ok) {
    if (!ok) throw new Error("Unbestätigter Zustand");
}

export async function selectDevice(call, ask, say = console.log, pause = sleep) {
    const before = await call("status");
    if (before.pending || !before.running) {
        say("Bitte warten, bis der Controller läuft und die Firmware bestätigt ist.");
        return false;
    }
    const rev = before.revision;
    const next = String(BigInt(rev) + 1n);
    const initial = await call("homekit-status",rev);
    if (!["online","empty","expired"].includes(initial.phase)) {
        say("Die HomeKit-Bridge ist noch nicht bereit. Bitte den Status prüfen.");
        return false;
    }
    const list = await call("homekit-list");
    check(list.revision === rev);
    const choices = list.devices.filter(d => d.eligible);
    say("\nLightHome · Geräte in Apple Home\n");
    if (!choices.length) {
        say("Keine aktiven, direkt verbundenen Zigbee-Geräte verfügbar.");
        return true;
    }
    choices.forEach((d,i) => say(`${i+1}. ${d.id}  ·  ${d.appleHome ? "sichtbar" : "ausgeblendet"}`));
    const choice = await ask("\nGerätenummer zum Ändern eingeben oder mit Enter beenden: ");
    if (!choice) return true;
    const device = choices[Number(choice)-1];
    if (!/^[1-9]\d*$/.test(choice) || !device) {
        say("Ungültige Nummer. Es wurde nichts geändert.");
        return false;
    }
    const {id, appleHome:from} = device;
    const to = !from;
    const config = await call("config");
    check(config.revision === rev);
    const expected = config.topology;
    const target = expected.lamps.find(d => d.id === id);
    check(target && (target.appleHome ?? false) === from);
    if (to) target.appleHome = true;
    else delete target.appleHome;
    const plan = await call("homekit-plan",rev,id,to ? "on" : "off");
    check(plan.revision === rev && plan.changed && plan["diff.colorProfile"] === false &&
        plan.lamps === expected.lamps.length && plan.wheels === expected.wheels.length &&
        isDeepStrictEqual(plan["diff.appleHome"],{id,from,to}));
    say(`\nRevision ${rev} → ${next} · ${id} in Apple Home ${to ? "anzeigen" : "ausblenden"}`);
    say(`${plan.lamps} Geräte und ${plan.wheels} Fernbedienungen bleiben konfiguriert. Das Farbprofil bleibt gleich.`);
    if (!to) say("Beim Ausblenden können Zuordnungen in Apple Home verloren gehen, etwa Räume oder Automationen.");
    say("Für diese Änderung muss der ESP neu starten. Die Steuerung pausiert kurz.");
    if ((await ask("Änderung speichern? Zum Bestätigen ja eingeben: ",120000)) !== "ja") {
        say("Keine Änderung gespeichert.");
        return true;
    }

    if ((await ask("ESP nach dem Speichern neu starten? Zum Bestätigen ja eingeben: ",120000)) !== "ja") {
        say("Ohne Neustart wird nichts geändert.");
        return true;
    }
    async function guardedStatus(revision) {
        const s = await call("status");
        check(s.revision === revision && s.slot === before.slot && !s.pending);
        return s;
    }
    check((await guardedStatus(rev)).running);
    let stopped = false;
    let bound = false;
    let restartRequested = false;
    try {
        await call("stop");
        for (let i=0; i<30; i++) {
            if (!(await guardedStatus(rev)).running) { stopped = true; break; }
            await pause(500);
        }
        check(stopped);
        // A lost acknowledgement is ambiguous. Read back once, never repeat apply.
        try { await call("apply",rev,plan.digest); } catch {}
        const actual = await call("config");
        check(actual.revision === next && isDeepStrictEqual(actual.topology, expected));
        check(!(await guardedStatus(next)).running);
        await call("rebind",next);
        bound = true;
        say(`Revision ${next} wurde gespeichert und überprüft. Apple Home aktualisiert sich nach dem Neustart.`);
        check(!(await guardedStatus(next)).running);
        restartRequested = true;
        await call("restart");
    } catch {
        // Resume only a revision that we knew was safe and ourselves stopped.
        if (stopped && !restartRequested) {
            const safe = bound ? next : rev;
            try {
                const state = await guardedStatus(safe);
                if (!state.running) await call("resume",safe);
                if ((await guardedStatus(safe)).running) {
                    say(bound ? "Die lokale Steuerung läuft wieder. Apple Home braucht noch einen Neustart." :
                        "Vorgang unterbrochen. Der Controller läuft wieder mit der bisherigen Konfiguration.");
                    return false;
                }
            } catch {}
        }
        say("Der Zustand nach dem Stopp ist unklar. Bitte Controller und gespeicherte Revision prüfen.");
        return false;
    }

    const restored = (mask,prior) => ((mask & prior) >>> 0) === (prior >>> 0);
    for (let i=0; i<40; i++) {
        await pause(1500);
        let s;
        try { s = await call("status"); } catch { continue; }
        check(s.revision === next && !s.pending && s.slot === before.slot);
        if (!s.running || !restored(s.lamps,before.lamps) || !restored(s.wheels,before.wheels)) continue;
        const hk = await call("homekit-status",next);
        if (hk.phase === "failed") break;
        if (!["online","empty","expired"].includes(hk.phase) || (initial.paired && !hk.paired)) continue;
        check(hk.devices === expected.lamps.filter(d => d.appleHome && d.enabled !== false && d.peer.type === "zigbee").length);
        if (hk.phase === "empty") say("Zum Koppeln bitte Einrichten.command öffnen.");
        say("Der Controller läuft. Bitte die Fernbedienungen einmal ausprobieren.");
        return true;
    }
    say("Die Wiederherstellung ist noch nicht bestätigt. Bitte Controller und Apple Home prüfen.");
    return false;
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    const terminal = createInterface({input:process.stdin,output:process.stdout});
    const abort = new AbortController();
    terminal.on("SIGINT", () => abort.abort());
    terminal.on("close", () => abort.abort());
    async function ask(prompt, timeout) {
        const signal = timeout ? AbortSignal.any([abort.signal,AbortSignal.timeout(timeout)]) : abort.signal;
        try { return (await terminal.question(prompt,{signal})).trim().toLowerCase(); }
        catch { return ""; }
    }
    try {
        check(process.stdin.isTTY);
        const dir = join(homedir(),"Library/Application Support/LightHome/esp32-admin");
        const host = readFileSync(join(dir,"ipv4"),"utf8").trim();
        const call = (...args) => {
            if (abort.signal.aborted && args[0] === "stop") throw new Error();
            return administer(host,join(dir,"admin.key"),args);
        };
        if (!await selectDevice(call,ask)) process.exitCode = 1;
    } catch {
        console.error("Vorgang nicht bestätigt. Bitte Verbindung, Controller und aktuelle Revision prüfen.");
        process.exitCode = 1;
    } finally { terminal.close(); }
}
