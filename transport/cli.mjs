import { clearDiscoveryPlaceholder, pairingCategories } from "./pairing-diagnostics.mjs";
import { appendFileSync } from "node:fs";
import { access, mkdir, writeFile, rm } from "node:fs/promises";
import { constants } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { config } from "@matter/nodejs/config";
import { runtimeHealth } from "./health.mjs";
import { Engine, prompt } from "./engine.mjs";
import { hasPowerGroup, loadConfiguration, profileCommand, targetsForEndpoint, wheelTargetIds } from "./configuration.mjs";

const work = process.env.BADLICHT_STATE_DIR ?? fileURLToPath(new URL("../.local/state/", import.meta.url));
const storage = join(work, "badlicht-fabric");
const lock = join(work, "badlicht-in-betrieb");
const binary = process.env.BADLICHT_BINARY ?? fileURLToPath(new URL("../target/debug/badlicht", import.meta.url));
const espLab = process.platform === "darwin" && process.env.LIGHTHOME_ESP_LAB === "1" &&
    Boolean(process.env.BADLICHT_STATE_DIR);
const fabricLabel = espLab ? "LightHome ESP" : process.platform === "linux" ? "Badlicht Pi" : "Badlicht Mac";
process.umask(0o077);

const [mode, role, ...extra] = process.argv.slice(2);
const appPairing = mode === "koppeln-app";
const pairing = appPairing || mode === "koppeln";
if (extra.length || (pairing ? typeof role !== "string" || !/^[a-z][a-z0-9-]{0,39}$/.test(role) :
    role !== undefined || !["status", "beobachten", "starten", "dienst"].includes(mode))) {
    console.error("Aufruf: Badlicht.command [status | koppeln lampe | koppeln rad | beobachten | starten | dienst]");
    process.exitCode = 2;
} else {
    try {
        await main();
    } catch (error) {
        if (!pairing) throw error;
        console.error("Die Kopplung konnte nicht sicher abgeschlossen werden.");
        process.exitCode = 1;
    }
}

async function main() {
    await mkdir(work, { recursive: true, mode: 0o700 });
    try {
        await mkdir(lock);
    } catch (error) {
        if (error.code !== "EEXIST") throw error;
        console.error("Badlicht ist bereits geöffnet. Das laufende Fenster zuerst mit Ctrl+C beenden.");
        process.exitCode = 1;
        return;
    }

    let controller;
    const engines = [];
    const runtimes = new Map();
    let gateway;
    let health;
    let bus;
    let groups;
    let pairingResult;
    let failure = "Der Matter-Controller konnte nicht gestartet werden.";
    const stopped = Promise.withResolvers();
    const pairingInput = new AbortController();
    const stop = () => {
        pairingInput.abort();
        stopped.resolve();
    };
    const fatal = () => {
        process.exitCode = 1;
        console.error("Der Badlicht-Dienst wurde wegen eines internen Fehlers gestoppt.");
        stop();
    };
    process.on("SIGINT", stop);
    process.on("SIGTERM", stop);
    try {
        await writeFile(join(lock, "PID"), String(process.pid), { mode: 0o600 });
        await mkdir(storage, { recursive: true, mode: 0o700 });

        failure = "Die Gerätekonfiguration konnte nicht gelesen werden.";
        const { lamps, wheels, roles, configRevision, colorProfile } = await loadConfiguration(work);
        if (pairing && !roles.has(role)) {
            console.error("Die Geräte-ID ist nicht für Matter-Kopplung konfiguriert.");
            process.exitCode = 2;
            return;
        }
        failure = "Der Matter-Controller konnte nicht gestartet werden.";

        // Configure the project-local store before matter.js loads its platform.
        config.defaultStoragePath = storage;
        config.loadConfigFile = false;
        config.loadProcessArgv = false;
        config.loadProcessEnv = false;
        const { ChangeNotificationService, ClientNode, ControllerBehavior, Environment, Logger, ObserverGroup,
            Seconds, ServerNode } = await import("@matter/main");
        const { GeneralCommissioning } = await import("@matter/main/clusters/general-commissioning");
        const { BasicInformationClient } = await import("@matter/main/behaviors/basic-information");
        const { lampEndpoint, wheelEndpoints, stateOf, freshStateOf, isConnected, isLampChange, wheelEvent,
            writeLamp } = await import("./devices.mjs");
        const { GroupControl, Runtime } = await import("./runtime.mjs");
        Logger.logPayloads = false;
        Logger.redactSecrets = true;
        Logger.level = "error";
        if (pairing) {
            // Onboarding failures can quote their input. Our own diagnostics never print it.
            Logger.destinations.default.add = () => {};
        }
        Environment.default.vars.set("runtime.signals", false);
        Environment.default.vars.set("runtime.unhandlederrors", false);
        Environment.default.vars.set("runtime.exitcode", false);

        controller = await ServerNode.create(ServerNode.RootEndpointWithoutGroupcast.with(ControllerBehavior), {
            id: "badlicht",
            commissioning: { enabled: false },
            controller: { adminFabricLabel: fabricLabel },
            network: { autoStartCommissionedPeers: false },
            subscriptions: { persistenceEnabled: false },
        });

        const peerFor = key => controller.peers.commissioned.find(peer => peer.id === key);
        const hardwareName = peer => peer.maybeStateOf(BasicInformationClient)?.productName || "Gerätename ausstehend";
        if (mode === "status") {
            for (const [key, { name }] of roles) {
                const peer = peerFor(key);
                console.log(`${name} – ${peer ? "gekoppelt (" + hardwareName(peer) + ")" : "keine Kopplung gespeichert"}`);
            }
            return;
        }

        if (pairing) {
            if (espLab) await clearDiscoveryPlaceholder(controller.peers, role);
            const definition = roles.get(role);
            const matchesRole = peer => definition.kind === "wheel" ? wheelEndpoints(peer).length === 9 :
                definition.lamps.every(lamp => Boolean(lampEndpoint(peer, lamp.endpoint, lamp.onOffOnly)));
            const savedPeer = peerFor(role);
            if (savedPeer) {
                if (!appPairing) {
                    console.log(`${definition.name} ist bereits mit ${fabricLabel} gekoppelt.`);
                }
                // A stored pairing can be present without a cached endpoint structure.
                // Only report a mismatch when we have a local structure to compare.
                pairingResult = [...savedPeer.endpoints].length > 0 && !matchesRole(savedPeer)
                    ? "LIGHTHOME_PAIR_MISMATCH" : "LIGHTHOME_PAIR_OK";
                return;
            }
            failure = "Kopplung fehlgeschlagen. Prüfe lokales Netzwerk, den geöffneten Kopplungsmodus und das richtige Gerät.";
            if (!appPairing) {
                console.log("Den Matter-QR-Inhalt (MT:) oder einen neuen Code aus Apple Home verwenden.");
            }
            let code = (await prompt(
                appPairing ? "" : "Matter-Code hier eingeben und Enter drücken. Die Eingabe bleibt unsichtbar. ",
                true,
                {
                    signal: pairingInput.signal,
                    onReady: appPairing ? () => console.log("LIGHTHOME_PAIR_READY") : undefined,
                },
            )).trim();
            let options = await pairingOptions(code);
            code = undefined;
            if (!options) {
                console.error("Erwartet wird ein einzelner Matter-QR-Inhalt (MT:) oder ein Code mit 11 oder 21 Ziffern.");
                process.exitCode = 2;
                return;
            }
            const discovery = controller.peers.commission({
                id: role,
                ...options,
                discoveryCapabilities: { onIpNetwork: true, ble: false },
                regulatoryLocation: GeneralCommissioning.RegulatoryLocationType.Indoor,
                regulatoryCountryCode: process.env.BADLICHT_MATTER_COUNTRY || "DE",
                autoSubscribe: false,
                timeout: Seconds(60),
            });
            options = undefined;
            if (!appPairing) console.log("Suche das freigegebene Gerät im lokalen Netz.");
            const peer = await Promise.race([discovery, stopped.promise.then(() => undefined)]);
            if (!peer) {
                discovery.stop();
                await discovery.catch(() => {});
                return;
            }
            const matched = matchesRole(peer);
            pairingResult = matched ? "LIGHTHOME_PAIR_OK" : "LIGHTHOME_PAIR_MISMATCH";
            if (!appPairing) {
                console.log(`Gekoppelt: ${hardwareName(peer)}.`);
                console.log(matched ? "Die erwarteten Matter-Endpunkte wurden gefunden." :
                    "Die erwarteten Matter-Endpunkte fehlen. Bitte die Gerätezuordnung prüfen, bevor du die Steuerung startest.");
            }
            return;
        }

        const active = mode === "starten" || mode === "dienst";
        const selectedLamps = [...lamps.values()].filter(lamp => !active || lamp.enabled !== false);
        const selectedWheels = [...wheels.values()].filter(wheel => peerFor(wheel.id));
        const subscriptions = new Map();
        const wheelControls = new Map();
        if (mode === "dienst") {
            health = runtimeHealth(work, configRevision, [
                ...[...lamps.values()].map(lamp => ({
                    id: lamp.id, name: lamp.name, kind: "lamp",
                    transport: lamp.gatewayId ? "tradfri" : "matter",
                    status: lamp.enabled === false ? "disabled" :
                        lamp.gatewayId || peerFor(lamp.peer) ? "waiting" : "unpaired",
                })),
                ...[...wheels.values()].map(wheel => ({
                    id: wheel.id, name: wheel.name, kind: "wheel", transport: "matter",
                    status: peerFor(wheel.id) ? "waiting" : "unpaired",
                })),
            ], {
                onTestChange(id) {
                    const slot = wheelControls.get(id);
                    if (!slot) return;
                    slot.generation++;
                    return Promise.all(slot.targets.map(runtime => runtime.resetWheelInput(slot.source)));
                },
            });
        }
        if (active) {
            failure = "Der lokale Rust-Dienst konnte nicht gestartet werden.";
            await access(binary, constants.X_OK);
            if (mode === "starten") {
                const answer = await prompt("Andere Steuerung für die Zielgeräte pausiert? Tippe ja und Enter. ");
                if (answer.trim().toLowerCase() !== "ja") return;
            }
        }

        let logged = 0;
        const trace = join(work, active ? "badlicht-live.log" : "badlicht-beobachtung.log");
        await writeFile(trace, "", { mode: 0o600 });
        const log = line => {
            console.log(line);
            if (logged++ < 1000) appendFileSync(trace, new Date().toISOString() + " " + line + "\n");
        };
        bus = new ObserverGroup();
        const sync = [];
        const onPeer = (peer, action, seconds) => {
            bus.on(peer.lifecycle.connectionStateChanged, action);
            bus.on(peer.lifecycle.seeded, action);
            sync.push(action);
            subscriptions.set(peer, seconds);
        };
        const matterLights = new Map();
        const gatewayLights = new Map();
        const matterWheels = new Map();
        if (active && selectedWheels.some(hasPowerGroup)) {
            const engine = new Engine(binary, fatal);
            engines.push(engine);
            await engine.ask("ping");
            groups = new GroupControl(engine, log, fatal);
        }

        for (const lamp of selectedLamps) {
            const peer = lamp.gatewayId ? undefined : peerFor(lamp.peer);
            if (!peer && !lamp.gatewayId) continue;
            const engine = active ? new Engine(binary, fatal) : undefined;
            if (engine) {
                engines.push(engine);
                await engine.ask(profileCommand(colorProfile));
            }
            const runtime = new Runtime({
                active, engine, log, fatal, lampName: lamp.name, transportName: lamp.gatewayId ? "TRÅDFRI" : "Matter",
                onOffOnly: lamp.onOffOnly,
                contact: () => health?.contact(lamp.id),
                recordAction: (command, result) => health?.lampAction(lamp.id, command, result),
                readLamp: () => lamp.gatewayId ? gateway?.readLamp(lamp.gatewayId) : stateOf(slot.endpoint, lamp.onOffOnly),
                refreshLamp: () => lamp.gatewayId ? gateway?.refreshLamp(lamp.gatewayId) : freshStateOf(slot.endpoint, lamp.onOffOnly),
                writeLamp: command => lamp.gatewayId ? gateway.writeLamp(lamp.gatewayId, command) :
                    writeLamp(slot.endpoint, command, lamp.onOffOnly),
            });
            const slot = { runtime, endpoint: undefined };
            runtimes.set(lamp.id, runtime);
            if (lamp.gatewayId) {
                gatewayLights.set(lamp.gatewayId, { runtime, id: lamp.id });
            } else {
                const slots = matterLights.get(peer) ?? [];
                slots.push(slot);
                matterLights.set(peer, slots);
                onPeer(peer, () => {
                    slot.endpoint = peer.lifecycle.isSeeded ? lampEndpoint(peer, lamp.endpoint, lamp.onOffOnly) : undefined;
                    const ready = Boolean(slot.endpoint && isConnected(peer));
                    runtime.lampConnection(ready);
                    health?.update(lamp.id, ready ? "connected" : "waiting");
                }, 30);
            }
        }

        for (const [source, wheel] of selectedWheels.entries()) {
            const peer = peerFor(wheel.id);
            const targets = [...wheelTargetIds(wheel)].map(id => runtimes.get(id)).filter(Boolean);
            const slot = { wheel, source, targets, ready: undefined, generation: 0, lastEvent: -1n };
            matterWheels.set(peer, slot);
            wheelControls.set(wheel.id, slot);
            onPeer(peer, () => {
                const ready = peer.lifecycle.isSeeded && wheelEndpoints(peer).length === 9 && isConnected(peer);
                if (ready === slot.ready) return;
                slot.ready = ready;
                health?.update(wheel.id, ready ? "connected" : "waiting");
                slot.generation++;
                log(ready ? `${wheel.name} verbunden.` : `${wheel.name} wartet auf Verbindung.`);
                for (const runtime of targets) runtime.wheelConnection(ready, source, wheel.name, false);
            }, 60);
        }
        bus.on(controller.env.get(ChangeNotificationService).change, change => {
            const peer = change.endpoint.ownerOfType(ClientNode.RootEndpoint);
            for (const slot of matterLights.get(peer) ?? []) {
                if (isLampChange(change, slot.endpoint)) slot.runtime.lampReport();
            }
            const wheel = matterWheels.get(peer);
            if (!wheel) return;
            const event = wheelEvent(change);
            if (!event || event.number <= wheel.lastEvent) return;
            wheel.lastEvent = event.number;
            if (!wheel.ready) return;
            if (health?.wheelEvent(wheel.wheel.id, event)) {
                log(`${wheel.wheel.name} Endpunkt ${event.endpoint}, Ereignis ${event.kind}, Anzahl ${event.count} (Rad-Test)`);
                return;
            }
            const ids = targetsForEndpoint(wheel.wheel, event.endpoint);
            const targets = ids.map(id => runtimes.get(id)).filter(Boolean);
            log(`${wheel.wheel.name} Endpunkt ${event.endpoint}, Ereignis ${event.kind}, Anzahl ${event.count}${ids.length ? "" : " (ohne Lampenziel)"}`);
            if (ids.length > 1) {
                if (!active) return;
                if (targets.length !== ids.length || targets.some(runtime => !runtime.lampReady)) {
                    if (event.kind === 1) log("Gruppenbedienung übersprungen. Eine Ziellampe ist deaktiviert oder nicht erreichbar.");
                    return;
                }
                if (event.endpoint % 3 === 0) {
                    const generation = wheel.generation;
                    const started = performance.now();
                    if (event.kind === 6 && event.count === 1) {
                        groups.toggle(targets, () => wheel.ready && wheel.generation === generation &&
                            performance.now() - started <= 2000);
                    }
                    return;
                }
            }
            for (const runtime of targets) runtime.wheelReport(event, wheel.source, wheel.wheel.name, false);
        });

        if (gatewayLights.size) {
            const { connectTradfri, loadTradfriCredentials } = await import("./tradfri.mjs");
            try {
                const credentials = await loadTradfriCredentials(join(work, "tradfri-gateway.json"));
                gateway = connectTradfri({ credentials,
                    onReport(id, state) {
                        const slot = gatewayLights.get(id);
                        if (!slot) return;
                        const { runtime } = slot;
                        health?.update(slot.id, state ? "connected" : "waiting");
                        runtime.lampConnection(Boolean(state));
                        if (state) runtime.lampReport();
                    },
                    onError: () => log("TRÅDFRI-Gateway wartet auf Wiederverbindung."),
                });
            } catch {
                log("TRÅDFRI-Gateway ist nicht eingerichtet oder die Anmeldedatei ist ungültig.");
            }
        }

        failure = "Die Verbindung zu den gespeicherten Matter-Geräten konnte nicht gestartet werden.";
        for (const [peer, interval] of subscriptions) {
            await peer.set({ network: { autoSubscribe: true, defaultSubscription: {
                minIntervalFloor: Seconds(0), maxIntervalCeiling: Seconds(interval),
            } } });
        }
        await controller.start();
        for (const peer of subscriptions.keys()) {
            peer.start().catch(() => log("Ein Matter-Gerät konnte nicht gestartet werden."));
        }
        console.log(active ? "Live-Steuerung läuft." : "Beobachtung läuft. Mit Ctrl+C beenden.");
        for (const update of sync) update();
        await health?.listen().catch(() => {
            console.error("Der Rad-Test konnte nicht aktiviert werden. Die Lichtsteuerung bleibt aktiv.");
        });
        await stopped.promise;
    } catch (error) {
        if (mode === "koppeln") {
            const categories = pairingCategories(error);
            for (const category of categories) console.error("category=" + category);
            if (categories.includes("MaximumCommissionedFabricsReachedError")) {
                failure = "Alle Matter-Plätze dieses Geräts sind belegt. Verbundene Dienste prüfen.";
            }
        }
        console.error(failure);
        process.exitCode = 1;
    } finally {
        bus?.close();
        health?.close();
        await groups?.queue;
        gateway?.close();
        await Promise.all([...runtimes.values()].map(runtime => runtime.stop()));
        await Promise.all(engines.map(engine => engine.close()));
        try {
            await controller?.close();
        } finally {
            await rm(lock, { recursive: true, force: true });
            process.off("SIGINT", stop);
            process.off("SIGTERM", stop);
        }
        if (appPairing && pairingResult) console.log(pairingResult);
    }
}

async function pairingOptions(code) {
    if (!code.startsWith("MT:")) {
        const pairingCode = code.replace(/[\s-]/g, "");
        if (!/^\d{11}(?:\d{10})?$/.test(pairingCode)) return;
        // Matter.js needs the short discriminator for manual discovery only.
        const { ManualPairingCodeCodec } = await import("@matter/main/types");
        try {
            const { shortDiscriminator } = ManualPairingCodeCodec.decode(pairingCode);
            return { pairingCode, shortDiscriminator };
        } catch {
            return undefined;
        }
    }

    const { QrPairingCodeCodec, MATTER_QR_CODE_SINGLE_PAYLOAD_MAX_LENGTH } = await import("@matter/main/types");
    if (code.length > MATTER_QR_CODE_SINGLE_PAYLOAD_MAX_LENGTH || !/^MT:[0-9A-Z.-]+$/.test(code)) return;
    try {
        const [{ passcode, discriminator, vendorId, productId }] = QrPairingCodeCodec.decode(code);
        return {
            passcode,
            discriminator,
            ...(vendorId !== undefined ? { vendorId } : {}),
            ...(productId !== undefined ? { productId } : {}),
        };
    } catch {
        // Codec errors can quote the setup payload. Keep only the generic error.
        return undefined;
    }
}
