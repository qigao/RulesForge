import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { test } from 'node:test';
import { priceOrder } from '../../examples/script_program/pricing_wasm.mjs';
import { instantiateRhs } from '../web/rhs.mjs';

if (process.argv.length !== 3) throw new Error('usage: node rhs_wasm_test.mjs <pricing.wasm>');

const wasm = await readFile(process.argv[2]);
const runRhs = await instantiateRhs(wasm);
const order = Object.freeze({ amount: 15, total: 0, done: false });
const calculatePrice = amount => ({ total: amount + 5 });

test('the second JS CALL receives the first result and the UPDATE consumes both', () => {
    const updated = priceOrder(runRhs, order, { calculatePrice, calculateTax: total => total * 2 });
    assert.deepEqual(updated, { amount: 15, total: 40, done: true });
});

test('a JS exception stops RHS before other commands and the instance remains reusable', () => {
    const failure = new Error('pricing failed');
    const call = (kind, index) => {
        assert.equal(index, 0);
        throw failure;
    };
    assert.throws(() => runRhs(0, call), error => error === failure);
    assert.throws(() => priceOrder(runRhs, order, { calculatePrice, calculateTax: () => { throw failure; } }),
        error => error === failure);
    assert.deepEqual(order, { amount: 15, total: 0, done: false });
    const updated = priceOrder(runRhs, order, { calculatePrice, calculateTax: total => total * 2 });
    assert.equal(updated.total, 40);
});

test('a non-numeric JS result fails the RHS', () => {
    assert.throws(() => priceOrder(runRhs, order, { calculatePrice, calculateTax: () => '40' }), TypeError);
});

test('invalid rule indices and asynchronous or reentrant handlers fail at the boundary', () => {
    assert.throws(() => runRhs(1, () => assert.fail('invalid rule invoked the host')), RangeError);
    assert.throws(() => runRhs(0, async () => {}), /must return undefined/);
    assert.throws(() => runRhs(0, () => runRhs(0, () => {})), /already executing/);
});
