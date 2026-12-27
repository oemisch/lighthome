import assert from "node:assert/strict";
import { execFile, spawnSync } from "node:child_process";
import { mkdtemp, rm, stat } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { test } from "node:test";
import { promisify } from "node:util";
import { config } from "@matter/nodejs/config";

test("exports an offline synthetic fabric only to a pipeline", async () => {
    const fixture = await mkdtemp(join(tmpdir(), "lighthome-export-test-"));
    const storage = join(fixture, "matter");
    const native = process.env.LIGHTHOME_NATIVE;
    const exporter = fileURLToPath(new URL("./export-fabric.mjs", import.meta.url));
    let lamp;
    try {
        config.defaultStoragePath = storage;
        config.loadConfigFile = false;
        config.loadProcessArgv = false;
        config.loadProcessEnv = false;

        const { ControllerBehavior, Endpoint, Environment, Logger, ServerNode } = await import("@matter/main");
        const { FabricAuthority, FabricBuilder, FabricManager } = await import("@matter/protocol");
        Logger.destinations.default.add = () => {};
        Environment.default.vars.set("runtime.signals", false);
        Environment.default.vars.set("mdns.networkInterface", process.platform === "darwin" ? "lo0" : "lo");

        const controller = await ServerNode.create(ServerNode.RootEndpointWithoutGroupcast.with(ControllerBehavior), {
            id: "badlicht",
            commissioning: { enabled: false },
            controller: { adminFabricLabel: "Synthetic only", ip: false, ble: false },
            network: { autoStartCommissionedPeers: false },
        });

        let expected;
        try {
            const authority = await controller.env.load(FabricAuthority);
            const fabric = await authority.createFabric({ adminFabricLabel: "Synthetic only" });
            await controller.peers.forAddress({ fabricIndex: fabric.fabricIndex, nodeId: 4660n }, { id: "fixture-lamp" });
            if (native) {
                const { AccessControlServer } = await import("@matter/main/behaviors/access-control");
                const { AccessControl } = await import("@matter/main/clusters/access-control");
                const { OnOffLightDevice } = await import("@matter/main/devices/on-off-light");
                lamp = await ServerNode.create(ServerNode.RootEndpointWithoutGroupcast, {
                    id: "fixture-lamp-server",
                    commissioning: { enabled: false },
                    network: { ipv4: false, ble: false, listeningAddressIpv6: "::1", port: 0 },
                });
                const manager = await lamp.env.load(FabricManager);
                const builder = await FabricBuilder.create(manager.crypto);
                await builder.setRootCert(fabric.rootCert);
                builder.setRootNodeId(fabric.rootNodeId)
                    .setIdentityProtectionKey(fabric.identityProtectionKey)
                    .setRootVendorId(fabric.rootVendorId)
                    .setLabel("Synthetic only");
                await builder.setOperationalCert(
                    await authority.ca.generateNoc(builder.publicKey, fabric.fabricId, 4660n, []),
                    authority.ca.icacCert,
                );
                const deviceFabric = await builder.build(manager.allocateFabricIndex());
                manager.addFabric(deviceFabric);
                await lamp.setStateOf(AccessControlServer, { acl: [{
                    fabricIndex: deviceFabric.fabricIndex,
                    privilege: AccessControl.AccessControlEntryPrivilege.Operate,
                    authMode: AccessControl.AccessControlEntryAuthMode.Case,
                    subjects: [fabric.nodeId],
                    targets: [],
                }] });
                await lamp.add(new Endpoint(OnOffLightDevice, { id: "lamp", number: 1, onOff: { onOff: true } }));
                await lamp.start();
            }
            const data = fabric.config;
            const hex = bytes => Buffer.from(bytes).toString("hex");
            expected = {
                privateKey: hex(data.keyPair.privateKey),
                rootCert: hex(data.rootCert),
                operationalCert: hex(data.operationalCert),
                ...(data.intermediateCACert?.length ? { intermediateCert: hex(data.intermediateCACert) } : {}),
                identityProtectionKey: hex(data.identityProtectionKey),
                vendorId: data.rootVendorId,
                localNodeId: String(data.nodeId),
                peers: { "fixture-lamp": "4660" },
            };
        } finally {
            await controller.close();
        }

        const run = spawnSync("bash", ["-o", "pipefail", "-c", '"$1" "$2" "$3" | cat',
            "export-test", process.execPath, exporter, storage], { encoding: "utf8", timeout: 90000 });
        assert.equal(run.status, 0, "offline export failed");
        assert.equal(run.stderr, "");
        const actual = JSON.parse(run.stdout);
        assert.equal(actual.privateKey.length, 64);
        assert.equal(actual.identityProtectionKey.length, 32);
        assert.ok(Object.keys(expected).every(key => JSON.stringify(actual[key]) === JSON.stringify(expected[key])),
            "export differs from synthetic source fabric");

        if (native) {
            const state = join(fixture, "controller.json");
            const throughPipe = (...args) => spawnSync(native, args, {
                input: run.stdout, encoding: "utf8", timeout: 10000,
            });
            const validation = throughPipe("validate-fabric");
            assert.equal(validation.status, 0, validation.stderr);
            const first = throughPipe("import-fabric", state);
            assert.equal(first.status, 0, first.stderr);
            const original = await stat(state);
            assert.equal(original.mode & 0o777, 0o600);
            const duplicate = throughPipe("import-fabric", state);
            assert.equal(duplicate.status, 1);
            assert.match(duplicate.stderr, /path may exist/);
            const after = await stat(state);
            assert.equal(after.ino, original.ino);
            assert.equal(after.mtimeMs, original.mtimeMs);
            const port = lamp.state.network.operationalPort;
            assert.ok(port > 0);
            const { stdout } = await promisify(execFile)(native,
                ["read-power", state, "fixture-lamp", `[::1]:${port}`, "1"], { timeout: 15000 });
            assert.deepEqual(JSON.parse(stdout), { on: true });
            const update = await promisify(execFile)(native,
                ["set-power", state, "fixture-lamp", `[::1]:${port}`, "1", "off"], { timeout: 15000 });
            assert.deepEqual(JSON.parse(update.stdout), { on: false });
        }

        const direct = spawnSync(process.execPath, [exporter, storage], { encoding: "utf8", timeout: 90000 });
        assert.equal(direct.status, 2);
        assert.equal(direct.stdout, "");
    } finally {
        await lamp?.close();
        await rm(fixture, { recursive: true, force: true });
    }
});
