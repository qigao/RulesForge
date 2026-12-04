export const RhsRequest = Object.freeze({
    command: 0,
    condition: 1,
    enterScope: 2,
    leaveScope: 3,
});

// Instantiate from a WebAssembly.Module or a buffer containing a compiled RHS rule pack.
export async function instantiateRhs(source) {
    let active;
    const module = source instanceof WebAssembly.Module ? source : await WebAssembly.compile(source);
    const instance = await WebAssembly.instantiate(module, {
        rulesforge: {
            request(kind, index) {
                if (active === undefined) throw new Error('RHS request outside a rule execution');
                try {
                    const result = active.request(kind, index);
                    if (kind === RhsRequest.condition && typeof result === 'boolean') {
                        return Number(result);
                    }
                    if (kind !== RhsRequest.condition && result === undefined) {
                        return 0;
                    }
                    throw new TypeError('RHS conditions must return a boolean and other requests must return undefined');
                } catch (error) {
                    active.failure = { error };
                    return -1;
                }
            },
        },
    });
    const execute = instance.exports.rulesforge_rhs_execute;
    if (typeof execute !== 'function') throw new TypeError('Missing RulesForge RHS export');

    return function runRhs(rule, request) {
        if (active !== undefined) throw new Error('A rule is already executing in this instance');
        if (!Number.isInteger(rule) || rule < 0 || rule > 0x7fffffff) {
            throw new RangeError('Invalid RHS rule index');
        }
        if (typeof request !== 'function') throw new TypeError('RHS request handler is required');
        active = { request };
        try {
            const status = execute(rule);
            if (active.failure) throw active.failure.error;
            if (status === -2) throw new RangeError(`No compiled RHS for rule ${rule}`);
            if (status !== 0) throw new Error(`Invalid RHS execution status ${status}`);
        } finally {
            active = undefined;
        }
    };
}
