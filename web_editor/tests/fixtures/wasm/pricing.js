export function calculate(amount) {
    if (amount === 13) throw new Error('Amount 13 cannot be priced');
    return { total: (amount + 5) * 2 };
}
