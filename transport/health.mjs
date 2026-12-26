import { renameSync, writeFileSync, unlinkSync } from "node:fs";
import { join } from "node:path";

// Only publish controller-independent device status. Keep pairing and gateway
// credentials in their own stores and never read them into this snapshot.
export function runtimeHealth(directory, configRevision, devices) {
    const startedAt = new Date().toISOString();
    const rows = new Map(devices.map(device => [device.id, { ...device }]));
    const target = join(directory, "runtime-status.json");
    const temporary = join(directory, `runtime-status.${process.pid}.tmp`);
    let timer;
    function write() {
        clearTimeout(timer);
        timer = undefined;
        try {
            const snapshot = {
                schemaVersion: 1, pid: process.pid, startedAt, updatedAt: new Date().toISOString(),
                configRevision, devices: [...rows.values()],
            };
            writeFileSync(temporary, JSON.stringify(snapshot) + "\n", { mode: 0o600 });
            renameSync(temporary, target);
        } catch {
            // Diagnostics must not interrupt running lights.
            try { unlinkSync(temporary); } catch { /* No temporary file to clean up. */ }
        }
    }
    write();
    return {
        update(id, status) {
            const row = rows.get(id);
            if (!row || row.status === status) return;
            row.status = status;
            if (!timer) {
                timer = setTimeout(write, 100);
                timer.unref();
            }
        },
        close() { clearTimeout(timer); },
    };
}
