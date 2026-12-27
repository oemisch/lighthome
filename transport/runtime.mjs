const pendingWindowMs = 700;
const maxInputAgeMs = 2000;

export class Runtime {
    constructor({ active, engine, readLamp, writeLamp, refreshLamp, log, fatal, lampName = "Türlicht", transportName = "Matter",
        onOffOnly = false, contact = () => {}, recordAction = () => {} }) {
        Object.assign(this, { active, engine, readLamp, writeLamp, refreshLamp, log, fatal, lampName,
            transportName, onOffOnly, contact, recordAction });
        this.queue = Promise.resolve();
        this.lampGeneration = 0;
        this.wheels = new Map();
    }

    enqueue(task) {
        this.queue = this.queue.then(async () => {
            if (!this.closed) await task();
        }).catch(this.fatal);
        return this.queue;
    }

    lampConnection(ready) {
        if (this.lampReady === ready) return;
        this.lampReady = ready;
        this.lampGeneration++;
        this.lastState = undefined;
        this.clearPending();
        this.log(ready ? `${this.lampName} verbunden.` : `${this.lampName} wartet auf Verbindung.`);
        this.enqueue(async () => { await this.engine?.ask("disconnect"); });
        if (ready) this.lampReport();
    }

    wheelSource(source) {
        if (!this.wheels.has(source)) this.wheels.set(source, { generation: 0, lastEvent: -1n });
        return this.wheels.get(source);
    }

    wheelConnection(ready, source = 0, name = "BILRESA", report = true) {
        const wheel = this.wheelSource(source);
        if (wheel.ready === ready) return;
        wheel.ready = ready;
        if (report) this.log(ready ? `${name} verbunden.` : `${name} wartet auf Verbindung.`);
        this.resetWheelInput(source);
    }

    resetWheelInput(source) {
        this.wheelSource(source).generation++;
        return this.enqueue(async () => { await this.engine?.ask(`wheel-disconnect ${source}`); });
    }

    lampReport() {
        const generation = this.lampGeneration;
        if (!this.lampReady || this.reportQueued === generation) return;
        this.reportQueued = generation;
        this.enqueue(async () => {
            if (this.reportQueued === generation) this.reportQueued = undefined;
            if (this.lampReady && generation === this.lampGeneration) await this.observe(this.readLamp());
        });
    }

    async observe(state) {
        if (!state) return;
        this.contact();
        const { on, level, mired, minMired = 0, maxMired = 0, color, colorKey, rgb } = state;
        const pending = this.pending;
        if (pending && (pending.on !== on || (pending.level !== undefined && pending.level !== level))) return;
        if (pending) this.clearPending();
        const key = `${on}/${level}/${mired}/${color ?? colorKey ?? ""}`;
        if (this.lastState === key) return;
        this.lastState = key;
        const details = color ? `, RGB ${color.join("/")}` :
            mired ? `, ${mired} mired (~${Math.round(1_000_000 / mired)} K)` : "";
        const dimmable = !this.onOffOnly && state.dimmable !== false;
        this.log(`${this.lampName} ${on ? "an" : "aus"}${dimmable ? `, Stufe ${level}/254${details}` : ""}`);
        if (!this.active) return;
        const generation = this.lampGeneration;
        const mode = rgb ? "rgb" : mired || (minMired && maxMired) ? "ct" : "level";
        const command = await this.engine.ask(
            `lamp ${on ? 1 : 0} ${level} ${mired ?? 0} ${mode} ${minMired} ${maxMired} ${color?.join(" ") ?? "-"}`,
        );
        if (command && generation === this.lampGeneration) await this.apply(command, generation, state);
    }

    wheelReport({ endpoint, kind, number, count }, source = 0, name = "BILRESA", report = true) {
        const wheel = this.wheelSource(source);
        if (number <= wheel.lastEvent) return;
        wheel.lastEvent = number;
        // The library emits the catch-up snapshot before the sustained subscription is live.
        if (!wheel.ready) return;
        if (report) this.log(`${name} Endpunkt ${endpoint}, Ereignis ${kind}, Anzahl ${count}`);
        if (!this.active || !this.lampReady) return;
        if (endpoint % 3 !== 0 && (this.onOffOnly || this.readLamp()?.dimmable === false)) return;
        const lampGeneration = this.lampGeneration;
        const wheelGeneration = wheel.generation;
        const time = Math.floor(performance.now());
        const current = () => lampGeneration === this.lampGeneration && wheelGeneration === wheel.generation;
        this.enqueue(async () => {
            if (!current() || performance.now() - time > maxInputAgeMs) return;
            const command = await this.engine.ask(`wheel ${source} ${endpoint} ${kind} ${number} ${time} ${count}`);
            if (!command) return;
            if (current()) await this.apply(command, lampGeneration);
            else if (lampGeneration === this.lampGeneration) await this.reconcile(lampGeneration);
        });
    }

    async apply(command, generation, trigger) {
        if (!this.lampReady || this.closed || generation !== this.lampGeneration) return;
        if (trigger) {
            const actual = this.readLamp();
            if (!actual?.on || actual.level !== trigger.level || actual.mired !== trigger.mired ||
                String(actual.color ?? actual.colorKey) !== String(trigger.color ?? trigger.colorKey)) {
                this.lampReport();
                return;
            }
        } else {
            // Keep queued notches incremental while earlier Matter reports are still in flight.
            this.expect(command, generation);
        }
        try {
            await this.writeLamp(command);
            this.recordAction(command, "accepted");
            this.log(`${this.transportName} bestätigt ${command.kind} ${command.value}`);
        } catch {
            this.recordAction(command, "failed");
            if (generation !== this.lampGeneration || this.closed) return;
            this.log("Lampenbefehl fehlgeschlagen. Der Zustand wird neu gelesen.");
            await this.reconcile(generation);
        }
    }

    expect(command, generation) {
        this.clearPending();
        const pending = {
            on: command.kind === "level" || command.value === 1,
            level: command.kind === "level" ? command.value : undefined,
        };
        pending.timeout = setTimeout(() => this.enqueue(async () => {
            if (this.pending === pending) await this.reconcile(generation);
        }), pendingWindowMs);
        this.pending = pending;
    }

    clearPending() {
        clearTimeout(this.pending?.timeout);
        this.pending = undefined;
    }

    async reconcile(generation) {
        if (generation !== this.lampGeneration || this.closed) return;
        const pending = this.pending;
        this.clearPending();
        let state;
        try {
            state = await this.refreshLamp();
        } catch {
            this.log(`${this.lampName} meldet gerade keinen Zustand.`);
        }
        if (generation !== this.lampGeneration || this.closed) return;
        // Reset optimistic wheel state if the peer did not confirm the requested value.
        if (!state || !pending || state.on !== pending.on ||
            (pending.level !== undefined && state.level !== pending.level)) {
            if (this.engine) await this.engine.ask("disconnect");
            this.lastState = undefined;
        }
        await this.observe(state);
    }

    async stop() {
        this.closed = true;
        this.clearPending();
        await this.queue;
    }

    async groupPowerState() {
        await this.queue;
        if (!this.active || !this.lampReady || this.closed) return;
        const state = this.readLamp();
        return state ? { on: this.pending?.on ?? state.on, generation: this.lampGeneration } : undefined;
    }

    groupPower(command, snapshot, current) {
        return this.enqueue(async () => {
            if (!current()) return;
            const prepared = await this.engine.ask(`request-power ${command.value}`);
            if (!prepared || this.lampGeneration !== snapshot.generation) return;
            if (current()) await this.apply(prepared, snapshot.generation);
            else await this.reconcile(snapshot.generation);
        });
    }
}

export class GroupControl {
    constructor(engine, log, fatal) {
        Object.assign(this, { engine, log, fatal });
        this.queue = Promise.resolve();
    }

    toggle(runtimes, current) {
        this.queue = this.queue.then(async () => {
            if (!current()) return;
            const snapshots = await Promise.all(runtimes.map(runtime => runtime.groupPowerState()));
            if (snapshots.some(state => !state)) {
                this.log("Gruppenschaltung übersprungen. Eine Ziellampe ist deaktiviert oder nicht erreichbar.");
                return;
            }
            if (!current()) return;
            const command = await this.engine.ask(`group-toggle ${snapshots.map(state => state.on ? 1 : 0).join(" ")}`);
            if (!command || command.kind !== "power") throw new Error("Ungültige Gruppenaktion");
            const canApply = () => current() && runtimes.every((runtime, index) =>
                runtime.lampGeneration === snapshots[index].generation);
            await Promise.all(runtimes.map((runtime, index) => runtime.groupPower(command, snapshots[index], canApply)));
        }).catch(this.fatal);
        return this.queue;
    }
}
