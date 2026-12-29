import assert from "node:assert/strict";
import test from "node:test";
import {clearDiscoveryPlaceholder, pairingCategories} from "./pairing-diagnostics.mjs";

test("discard only the matching offline, unregistered discovery placeholder", async () => {
    for (const [changes, allowed] of [
        [{},true], [{id:"other"},false], [{peerAddress:{}},false], [{fabricIndexOnPeer:1},false],
        [{lifecycle:{isCommissioned:true,isOnline:false}},false],
        [{lifecycle:{isCommissioned:false,isOnline:true}},false], [{lifecycle:{}},false],
    ]) {
        let deleted = false;
        const peer = {id:"dial", lifecycle:{isCommissioned:false,isOnline:false},
            delete:async()=>{deleted=true;}, ...changes};
        const peers = Object.assign([peer],{commissioned:[]});
        await clearDiscoveryPlaceholder(peers,"dial");
        assert.equal(deleted,allowed);
        deleted=false;
        peers.commissioned.push({id:"dial"});
        await clearDiscoveryPlaceholder(peers,"dial");
        assert.equal(deleted,false);
    }
});
test("report only fixed categories for nested, repeated and cyclic failures",()=>{
    class MaximumCommissionedFabricsReachedError extends Error {}
    const failure = new MaximumCommissionedFabricsReachedError("never log this");
    const aggregate = new AggregateError([failure,failure,{constructor:{name:"private"}}]);
    failure.cause=aggregate;
    assert.deepEqual(pairingCategories(aggregate),["AggregateError","MaximumCommissionedFabricsReachedError"]);
});
