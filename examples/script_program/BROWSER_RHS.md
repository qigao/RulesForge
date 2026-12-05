# RulesForge browser RHS pricing example

`pricing.wasm` contains the compiled RHS of the pricing rule. The two JavaScript
modules invoke that RHS for an Order that has already matched. They supply the
pricing and tax callbacks and apply the result to a copy of the Order. The
archive manifest identifies the source commit and the module's SHA-256 digest.

Extract the archive, serve its root over HTTP, and use this script in a page
served from the same directory.

```html
<script type="module">
import { instantiateRhs } from './rulesforge/web/rhs.mjs';
import { priceOrder } from './examples/script_program/pricing_wasm.mjs';

const response = await fetch('./pricing.wasm');
if (!response.ok) throw new Error(`Failed to load pricing.wasm (${response.status})`);
const runRhs = await instantiateRhs(await response.arrayBuffer());
const priced = priceOrder(runRhs, { amount: 15, total: 0, done: false }, {
    calculatePrice: amount => ({ total: amount + 5 }),
    calculateTax: total => total * 2,
});
console.log(priced); // { amount: 15, total: 40, done: true }
</script>
```

Full rule matching, DataBind and ToadScript run in the native host. Use
RulesForge Studio to compile and try editor drafts.
[Wasm and ToadScript deployment](https://github.com/qigao/RulesForge/blob/master/docs/DEPLOYMENT.md#http-execution-with-turbowasm)
