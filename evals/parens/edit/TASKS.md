# Changes to `shop.pure`

Make these changes one at a time, in order. Each must keep every existing behaviour except where it says otherwise.
Function names, parameters and results named here are what a test suite will call, so keep them exactly.

## T1. Refunds
Add status 4, named `"refunded"`: `st-name` and `st-of` know it, and `(transition s "refund")` moves a shipped order (2) to 4; from any other status it is -1.

## T2. An items route
`route-of` returns 6 for `/orders/ID/items` (ID as for the other order routes), and `method-ok` allows only GET on route 6.

## T3. Units in the order JSON
`order-json` gains a member `"units"` (the total quantity of all items, as a JSON number) right after `"status"`:
`{"id":7,"status":"cart","units":3,"items":[...],"total":"..."}`.

## T4. A bulk coupon
Coupon `"BULK"` gives 15% off (rounded down, like the others) when the order has at least 10 units in total; otherwise 0.
It sits between SAVE20 and HALF: no other coupon behaves differently.

## T5. Mexico
Shipping to `"MX"` costs 12.00, and the free shipping from 100.00 applies to MX too. Tax for MX is 16% of the net amount (subtotal minus discount), rounded down.

## T6. Stricter validation
- `check-item`: a price above 1000000 (10,000.00) is invalid (`"price"`).
- `check-order`: more than 20 items is invalid (`"items"`), checked right after the empty case.
- `check-order`: a coupon that is not "" must be one of SAVE10, SAVE20, BULK, HALF, else `"coupon"`; this check comes after country and before the items' own checks.

## T7. A receipt line
Add `(def receipt-line ((o order)) bytes ...)`: `ORDER #<id> <status name>: <units> unit(s), total <money>` where `<money>` is as in the JSON without quotes and the word is `unit` when units is 1, else `units`.
Example: order 7, status cart, items 2 × 15.00 and 1 × 20.00, no coupon, shipped to CA: `ORDER #7 cart: 3 units, total 61.50`.

## T8. Cancelling a paid order needs to be quick
`transition` takes a third parameter, `now` (seconds): `(def transition (s (action bytes) now) ...)`. Cancelling a cart (0) is always allowed; cancelling a paid order (1) is allowed only when `now` is less than the order's `created` plus 3600, so `transition` also needs the creation time: make it `(def transition (s (action bytes) now created) ...)`. Every other action ignores `now` and `created`. Update the existing tests that call `transition`.
