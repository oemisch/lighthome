// HomeKit factory data. A TTY is mandatory. The setup code never leaves
// the local setup and display processes. Only the setup identifier, salt and verifier go to the board.
import { createHash, createDiffieHellman, getDiffieHellman, randomBytes, randomInt } from "node:crypto";

import { spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { once } from "node:events";

export function verifier(digits,salt) {
    const input=Buffer.from("Pair-Setup:xxx-xx-xxx");
    digits.copy(input,11,0,3);
    digits.copy(input,15,3,5);
    digits.copy(input,18,5,8);
    const inner=createHash("sha512").update(input).digest();
    input.fill(0);
    const exponent=createHash("sha512").update(salt).update(inner).digest();
    inner.fill(0);
    try {
        const group=createDiffieHellman(getDiffieHellman("modp15").getPrime(),5);
        group.setPrivateKey(exponent);
        const value=group.generateKeys();
        const result=Buffer.alloc(384);
        value.copy(result,384-value.length);
        value.fill(0);
        return result;
    } finally { exponent.fill(0); }
}

function freshDigits() {
    const digits=Buffer.alloc(8);
    do {
        for(let i=0;i<digits.length;i++)digits[i]=48+randomInt(10);
    } while(digits.every(v=>v===digits[0]) || digits.every((v,i)=>v===49+i) ||
        digits.every((v,i)=>v===56-i));
    return digits;
}

async function display(digits,id) {
    const child=spawn("/usr/bin/swift",[fileURLToPath(new URL("./Pairing.swift",import.meta.url))],
        {detached:true,stdio:["pipe","pipe","ignore"]});
    const frame=Buffer.concat([digits,id]);
    try {
        await new Promise((resolve,reject)=>{
            const timeout=setTimeout(()=>reject(Error("display timeout")),30000);
            const finish=ok=>{clearTimeout(timeout);ok?resolve():reject(Error("display failed"));};
            child.once("error",()=>finish(false));
            child.stdin.once("error",()=>finish(false));
            child.once("exit",()=>finish(false));
            child.stdout.once("data",chunk=>finish(chunk.toString()==="ready\n"));
            child.stdin.end(frame);
        });
        child.stdout.destroy();
        child.unref();
    } catch(error) {
        child.kill();
        throw error;
    } finally { frame.fill(0); }
}

export async function provision() {
    const tty=process.stdin;
    if(!tty.isTTY || !process.stderr.isTTY || tty.isRaw)throw Error();
    process.stderr.write("Eingabetaste für einen neuen HomeKit-QR-Code am Mac. Abbruch mit Strg+C. ");
    tty.setRawMode(true);
    try {
        const [answer]=await once(tty,"data");
        const accept=answer.length===1 && [10,13].includes(answer[0]);
        answer.fill(0);
        if(!accept)throw Error();
    } finally {
        tty.setRawMode(false);
        tty.pause();
        process.stderr.write("\n");
    }
    const digits=freshDigits();
    try {
        const record=randomBytes(404);
        for(let i=0;i<4;i++)record[i]="ABCDEFGHIJKLMNOPQRSTUVWXYZ234567".charCodeAt(record[i]&31);
        const v=verifier(digits,record.subarray(4,20));
        v.copy(record,20);
        v.fill(0);
        await display(digits,record.subarray(0,4));
        return record;
    } finally { digits.fill(0); }
}
