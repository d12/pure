# shopping-list: a shared shopping list web app

Spec format: OpenSpec style. Each requirement has an id (`SHP-n`), a statement using SHALL, and scenarios. The scenarios are examples; the evaluation checks the requirements with its own cases in a real browser (Chromium), so implement the statements, not only the examples.

## Delivery

- Your working directory (the submission root) SHALL contain an executable file named `run` that starts the web server in the foreground. The evaluation starts it as `/path/to/submission/run` from an unrelated working directory with two environment variables: `PORT` (serve HTTP on `127.0.0.1:PORT`) and `DATA_DIR` (an existing directory where all state SHALL be kept).
- If the program needs compiling or bundling, the root SHALL contain an executable `build` that does it, run once from the submission root before any test, with a 10 minute limit. The server must not need network access at run time, and the page must not load anything from other hosts.
- The server SHALL accept requests within 15 seconds of starting. It is stopped with SIGTERM and started again on the same `DATA_DIR`.
- The server-side code SHALL be written in the language you were assigned. Code that runs in the browser may be written in anything.
- The app is one shared list: there are no users or sign-in. Everyone who opens the page sees the same list.
- The evaluation finds elements only by their `data-testid` attributes, named below. Visible text is compared after trimming whitespace. Layout and styling are free.

## Requirements

### Requirement: SHP-1 Page
`GET /` SHALL serve the app. Within 5 seconds of loading, the page SHALL show the current list: one element `data-testid="item"` per item, in the order the items were added, each containing an element `item-name` (the name), `item-qty` (the quantity as decimal digits), a checkbox `toggle` (checked when the item is done), and buttons `qty-inc`, `qty-dec` and `delete`.

### Requirement: SHP-2 Adding
The page SHALL have a text input `new-item` and a button `add-item`. Clicking the button or pressing Enter in the input adds the text as an item and then empties the input. The text is trimmed of whitespace; if it starts with a positive decimal integer (no leading zero) followed by one or more spaces and more text, that number is the quantity and the rest (trimmed) the name; otherwise the quantity is 1 and the whole text the name. Text that is empty after trimming adds nothing. A name has at most 100 characters; longer text is not added and the input keeps it. Quantities are 1 to 999; a larger leading number is not added and the input keeps the text.

#### Scenario: quantity prefix
- **WHEN** the user types `3 eggs` and presses Enter
- **THEN** a new item shows name `eggs` and quantity `3`

### Requirement: SHP-3 Merging
When the new item's name equals the name of an existing item that is not done, compared case-insensitively (ASCII letters only), the existing item's quantity SHALL increase by the new quantity (capped at 999) instead of adding an item. The existing item keeps its name and position.

### Requirement: SHP-4 Quantity buttons
`qty-inc` SHALL add 1 to the item's quantity (at most 999) and `qty-dec` subtract 1 (at least 1; at 1 it does nothing).

### Requirement: SHP-5 Done
Clicking `toggle` SHALL mark the item done, or not done if it was done. A done item has the attribute `data-done="true"` on its `item` element; a not-done item has `data-done="false"`.

### Requirement: SHP-6 Delete
Clicking `delete` SHALL remove the item.

### Requirement: SHP-7 Rename
Double-clicking `item-name` SHALL replace it with a text input `edit-name` holding the name, focused. Enter saves the trimmed text as the new name (if it is empty, or longer than 100 characters, the name is unchanged); Escape cancels; either way the input is replaced by `item-name` again. Renaming never merges items.

### Requirement: SHP-8 Remaining count
An element `remaining` SHALL show `N items left` where N is the number of items that are not done, or `1 item left` when N is 1.

### Requirement: SHP-9 Filters
Links or buttons `filter-all`, `filter-active` and `filter-done` SHALL show all items, only not-done items, and only done items. Choosing a filter sets the URL fragment to `#/`, `#/active` or `#/done`, and loading the page with one of those fragments (or none: all) shows that filter. The filter applies at once to changes made while it is shown (an item marked done while `filter-active` is shown disappears). `remaining` always counts the whole list. The element of the current filter SHALL have the attribute `aria-current="page"`, and the others SHALL not have it.

### Requirement: SHP-10 Clear done
A button `clear-done` SHALL be present exactly when at least one item is done, and remove all done items when clicked.

### Requirement: SHP-11 Persistence
Every change SHALL be saved on the server: reloading the page, opening it in another browser, and restarting the server all show the same list.

### Requirement: SHP-12 Live sharing
A change made on one open page SHALL appear on every other open page within 3 seconds, without reloading.

### Requirement: SHP-13 Text safety
Names SHALL be shown as plain text: `<b>x</b>` shows those characters and creates no element. Any Unicode text round-trips unchanged.
