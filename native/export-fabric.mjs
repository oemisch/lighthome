#!/usr/bin/env node
import { fstatSync } from "node:fs";
import { cp, lstat, mkdtemp, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { config } from "@matter/nodejs/config";

process.umask(0o077);

if (process.argv.length !== 3 || !fstatSync(1).isFIFO()) {
    console.error("Usage: node native/export-fabric.mjs OFFLINE_FABRIC_DIRECTORY | lighthome-native import-fabric STATE");
    process.exitCode = 2;
} else {
    try {
        const payload = await exportFabric(process.argv[2]);
        await new Promise((resolve, reject) => {
            process.stdout.write(JSON.stringify(payload) + "\n", error => error ? reject(error) : resolve());
        });
    } catch {
        // A library error may contain fabric material. Never print it.
        console.error("Fabric export failed. Check that the offline directory contains one LightHome controller fabric.");
        process.exitCode = 1;
    }
}

async function exportFabric(source) {
    const scratch = await mkdtemp(join(tmpdir(), "lighthome-fabric-"));
    try {
        const storage = join(scratch, "storage");
        if (!(await lstat(source)).isDirectory()) throw new Error("Expected directory");
        await cp(source, storage, {
            recursive: true,
            filter: async path => {
                const entry = await lstat(path);
                if (!entry.isFile() && !entry.isDirectory()) throw new Error("Unexpected storage entry");
                return true;
            },
        });

        config.defaultStoragePath = storage;
        config.loadConfigFile = false;
        config.loadProcessArgv = false;
        config.loadProcessEnv = false;

        const { ControllerBehavior, Environment, Logger, ServerNode } = await import("@matter/main");
        const { FabricAuthority } = await import("@matter/protocol");
        Logger.logPayloads = false;
        Logger.redactSecrets = true;
        Logger.destinations.default.add = () => {};
        Environment.default.vars.set("runtime.signals", false);
        Environment.default.vars.set("runtime.unhandlederrors", false);
        Environment.default.vars.set("runtime.exitcode", false);

        const controller = await ServerNode.create(ServerNode.RootEndpointWithoutGroupcast.with(ControllerBehavior), {
            id: "badlicht",
            commissioning: { enabled: false },
            controller: { adminFabricLabel: "Badlicht Pi", ip: false, ble: false },
            network: { autoStartCommissionedPeers: false },
            subscriptions: { persistenceEnabled: false },
        });

        try {
            const authority = await controller.env.load(FabricAuthority);
            if (authority.fabrics.length !== 1) throw new Error("Expected one fabric");
            const [fabric] = authority.fabrics;
            const data = fabric.config;
            const peers = Object.create(null);
            for (const peer of controller.peers) {
                await peer.construction;
            }
            for (const peer of controller.peers.commissioned) {
                const address = peer.peerAddress;
                if (address?.fabricIndex !== fabric.fabricIndex) throw new Error("Unexpected peer fabric");
                peers[peer.id] = String(address.nodeId);
            }

            return {
                privateKey: hex(data.keyPair.privateKey),
                rootCert: hex(data.rootCert),
                operationalCert: hex(data.operationalCert),
                ...(data.intermediateCACert?.length ? { intermediateCert: hex(data.intermediateCACert) } : {}),
                identityProtectionKey: hex(data.identityProtectionKey),
                vendorId: data.rootVendorId,
                localNodeId: String(data.nodeId),
                peers,
            };
        } finally {
            await controller.close();
        }
    } finally {
        await rm(scratch, { recursive: true, force: true });
    }
}

function hex(bytes) {
    return Buffer.from(bytes).toString("hex");
}
