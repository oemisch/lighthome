// Offline collector: copy ONLY the documented public inventory result lines
// from one isolated board. No serial connection, no configuration changes,
// no output whatsoever until the complete snapshot passes validation.
import { pathToFileURL } from "node:url";
import { parseMigrationInventory } from "./migration-inventory.mjs";

const MAX_LINES=65+64*34+1+64;
const MAX_INPUT=MAX_LINES*514;
const require=(condition)=>{if(!condition)throw new Error("Invalid inventory result stream");};

export function collectInventory(text) {
    require(typeof text==="string" && text.length<=MAX_INPUT &&
        /^[\x20-\x7e\r\n]*$/.test(text));
    const lines=text.split(/\r?\n/).filter(line=>line!=="");
    require(lines.length>0&&lines.length<=MAX_LINES&&lines.every(line=>line.length<=512&&!line.includes("\r")));
    const result={fabricPeers:[],matterInspections:[],zigbeeNetwork:null,zigbeeProbes:[]};
    require(lines[0].startsWith("owned local_node="));
    result.fabricPeers.push(lines[0]);
    let index=1;
    while(index<lines.length&&lines[index].startsWith("peer="))
        result.fabricPeers.push(lines[index++]);
    // Never skip an incomplete block or choose a convenient result among
    // repeated/mixed inspections: the shared validator rejects duplicates.
    while(index<lines.length&&lines[index].startsWith("Matter inventory: ")) {
        const group=[lines[index++]];
        while(index<lines.length&&lines[index].startsWith("Matter endpoint: "))
            group.push(lines[index++]);
        require(index<lines.length&&lines[index].startsWith("Matter inventory complete: "));
        group.push(lines[index++]);
        result.matterInspections.push(group);
    }
    if(index<lines.length&&lines[index].startsWith("Zigbee network: "))
        result.zigbeeNetwork=lines[index++];
    while(index<lines.length&&lines[index].startsWith("Zigbee probe: "))
        result.zigbeeProbes.push(lines[index++]);
    require(index===lines.length);
    parseMigrationInventory(result);
    return result;
}

if(process.argv[1]&&import.meta.url===pathToFileURL(process.argv[1]).href){
    try {
        require(process.argv.length===2);
        // Bound memory even for a pipe; do not dump input, parser exceptions
        // or arbitrary terminal output to stdout or stderr.
        const chunks=[];
        let size=0;
        for await(const chunk of process.stdin){
            size+=chunk.length;
            require(size<=MAX_INPUT);
            chunks.push(chunk);
        }
        const bytes=Buffer.concat(chunks,size);
        // Non-ASCII cannot silently become an ASCII lookalike.
        require(bytes.every(byte=>byte<=127));
        const result=collectInventory(bytes.toString("utf8"));
        process.stdout.write(JSON.stringify(result,null,2)+"\n");
    } catch {
        console.error("Inventory rejected. Provide only complete public result lines in ledger, Matter inspections, Zigbee network and probe order; no serial logs or credentials.");
        process.exitCode=1;
    }
}
