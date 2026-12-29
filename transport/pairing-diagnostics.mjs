// Only use in the isolated lab store, before starting discovery.
// A previous attempt can persist the requested ID without a commissioned peer.
export async function clearDiscoveryPlaceholder(peers, role) {
    const candidates = [...peers];
    for (const candidate of candidates) await candidate.construction;
    const matches = candidates.filter(peer => peer.id === role);
    if (matches.length !== 1 || peers.commissioned.some(peer => peer.id === role)) return;
    const [peer] = matches;
    if (peer.lifecycle.isCommissioned === false && peer.lifecycle.isOnline === false &&
        peer.peerAddress === undefined && peer.fabricIndexOnPeer === undefined) {
        await peer.delete();
    }
}

export function pairingCategories(error) {
    const categories = new Set();
    // Fixed categories only. Library messages and stack traces can contain setup data.
    const known = [
        "MaximumCommissionedFabricsReachedError", "DeviceAlreadyCommissionedToThisFabricError", "FabricLabelConflictError",
        "CommissioningTimeoutError", "OperativeConnectionFailedError", "DeviceAttestationError",
        "CommissioningError", "StatusResponseError", "NodeIdConflictError",
        "DiscoveryError", "ValidationError", "TimeoutError",
        "DeviceNotDiscoveredError", "DiscoveryAggregateError", "DiscoveryIncompleteError",
        "NoDiscoveryTransportError", "UnexpectedDataError", "UnknownNodeError",
        "ChannelNotConnectedError", "RetransmissionLimitReachedError", "PeerCommunicationError",
        "SessionClosedError", "TransactionFlowError", "InvalidStateError",
        "MatterError", "AggregateError", "PasscodeMismatchError",
        "PairRetransmissionLimitReachedError", "PeerAckMissingError", "PeerMessageMissingError",
        "NoResponseTimeoutError", "PeerUnreachableError", "PeerUnresponsiveError",
        "NetworkError", "NetworkUnreachableError", "ChannelStatusResponseError",
        "IdentityConflictError", "FabricOperationInProgressError", "BusyError",
        "FailsafeExpiredError", "MatterFlowError", "InternalError",
        "ImplementationError", "Error", "TypeError",
    ];
    const pending = [error];
    for (let i = 0; i < pending.length && i < 12; i++) {
        const cause = pending[i];
        if (!cause) continue;
        if (cause.cause) pending.push(cause.cause);
        if (Array.isArray(cause.errors)) pending.push(...cause.errors.slice(0, 6));
        const category = known.find(name => name === cause.constructor?.name);
        if (category) categories.add(category);
    }
    return [...categories];
}
