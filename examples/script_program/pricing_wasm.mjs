import { RhsRequest } from '../../rulesforge/web/rhs.mjs';

function priceNumber(value) {
    if (!Number.isFinite(value)) throw new TypeError('Expected a finite pricing number');
    return value;
}

// Execute the Price RHS from rulesforge/tests/fixtures/program/pricing.rfl for a matched Order.
// The command indices correspond to the two CALL statements and the final UPDATE in that pack.
export function priceOrder(runRhs, order, { calculatePrice, calculateTax }) {
    let price;
    let total;
    let updated;
    let nextCommand = 0;
    runRhs(0, (kind, index) => {
        if (kind !== RhsRequest.command || index !== nextCommand++) {
            throw new Error(`Unexpected pricing request ${kind} at index ${index}`);
        }
        switch (index) {
            case 0:
                price = priceNumber(calculatePrice(priceNumber(order.amount)).total);
                break;
            case 1:
                total = priceNumber(calculateTax(price));
                break;
            case 2:
                updated = { ...order, total, done: true };
                break;
            default:
                throw new Error(`Unexpected pricing command ${index}`);
        }
    });
    if (updated === undefined) throw new Error('Pricing rule did not update the Order');
    return updated;
}
