# ledger: a plain-text accounting command

Spec format: OpenSpec style. Each requirement has an id (`LED-n`), a statement using SHALL, and scenarios. The scenarios here are examples; the evaluation checks the requirements with its own cases, so implement the statements, not only the examples.

## Delivery

- Your working directory (the submission root) SHALL contain an executable file named `run`. The evaluation calls it as `/path/to/submission/run ARGS...` from an unrelated working directory, so `run` must not assume the current directory is the submission root.
- If the program needs compiling, the root SHALL contain an executable `build` that compiles it. It is run once, from the submission root, before any test, with a 10 minute limit. `run` must not compile on each call (a first-call compile is tolerated but counts against the 10 s per-call limit).
- Each call SHALL finish within 10 seconds on inputs up to 10,000 transactions.
- Everything the program writes to stdout is compared byte for byte. Lines end with `\n`, including the last one. Nothing is printed for an empty result.

## Journal file format

### Requirement: LED-1 Lines
The journal SHALL be read as UTF-8 text split on `\n` (a `\r` before the `\n` is removed). Blank lines (empty or whitespace only) and lines whose first non-whitespace character is `;` or `#` SHALL be ignored. Line numbers count every line, from 1.

### Requirement: LED-2 Transaction headers
A line that does not start with whitespace SHALL be a transaction header: a date `YYYY-MM-DD`, then at least one space or tab, then a description (the rest of the line with surrounding whitespace removed), or the date alone (empty description). The date SHALL be a real calendar date (leap years per the Gregorian rules). Anything else on a non-indented line is an error.

### Requirement: LED-3 Postings
A line that starts with a space or tab SHALL be a posting of the transaction above it. After the leading whitespace comes an account name, then optionally a separator and an amount. The separator is two or more spaces, or one or more tabs (mixed with spaces). A `;` and everything after it on a posting line is a comment and is ignored, as is trailing whitespace. A posting line before any transaction header is an error.

#### Scenario: comment and tab
- **WHEN** a posting line is `\texpenses:food\t12.50 ; lunch`
- **THEN** the posting is account `expenses:food`, amount 12.50

### Requirement: LED-4 Account names
An account name SHALL be one or more segments joined by `:`. A segment is non-empty, does not start or end with a space, and may contain single spaces (never two in a row), and no tab or `;`. `assets:bank:checking`, `expenses:eating out` are valid; `assets::bank`, `:assets`, `assets:` are errors.

### Requirement: LED-5 Amounts
An amount SHALL be an optional `-`, one or more decimal digits, and optionally `.` followed by one or two digits (`5`, `-5`, `5.5`, `5.50`, `0.07`). Anything else (`5.`, `.5`, `5.123`, `1,000`, `+5`, `$5`) is an error. Amounts are exact: arithmetic is in cents with no rounding. Absolute values are at most 999,999,999,999.99 and no total in a valid file exceeds that.

### Requirement: LED-6 Balancing
Each transaction SHALL have at least two postings. At most one posting in a transaction may omit its amount; it receives the negated sum of the others. After that, the amounts of each transaction SHALL sum to exactly zero. A transaction with one posting or that does not balance is an error reported at its header line; a second posting without an amount is an error reported at that posting's line.

### Requirement: LED-7 Errors
When the journal is invalid, the command SHALL print nothing to stdout, print exactly one line to stderr starting with `error: FILE:LINE: ` (FILE as given on the command line, LINE the first offending line in file order) followed by a message of your choice, and exit with status 2. When the file cannot be read, the command SHALL print a line starting with `error: ` to stderr and exit with status 1.

#### Scenario: unbalanced
- **WHEN** file `j.txt` has a transaction at line 4 whose postings sum to 1.00
- **THEN** stderr is `error: j.txt:4: ...` and the exit status is 2

## Command line

### Requirement: LED-8 Usage
The command line SHALL be `run COMMAND FILE [OPTION...] [PATTERN...]` where COMMAND is one of `balance`, `register`, `accounts`, `check`. Options may appear anywhere after FILE, interleaved with patterns: `--begin DATE`, `--end DATE`, `--depth N` (positive integer; `balance` only), `--flat` (`balance` only). A missing or unknown command, missing FILE, unknown option, option missing its value, invalid DATE or N, or an option given to a command that does not take it SHALL print a message to stderr and exit with status 64, without reading the file. The last occurrence of a repeated option wins.

### Requirement: LED-9 Filters
`--begin DATE` SHALL keep transactions dated on or after DATE; `--end DATE` SHALL keep transactions dated before DATE. A PATTERN SHALL match an account whose full name equals the pattern or starts with the pattern followed by `:` (case-sensitive; `assets:bank` matches `assets:bank:checking`, not `assets:banking`). With patterns, only postings whose account matches at least one pattern are kept. Filters select postings; the whole file is still validated first.

### Requirement: LED-10 Order
Transactions SHALL be processed in date order; transactions with the same date keep their order in the file. Postings keep their order within a transaction.

## Output formats

### Requirement: LED-11 Money format
Every amount printed SHALL have exactly two decimals, a `-` sign for negative values (never for zero), and `,` between each group of three integer digits: `0.00`, `-5.00`, `1,234.50`, `-1,000,000.00`.

### Requirement: LED-12 balance
`balance` SHALL print the account tree of the kept postings. Each account that has kept postings, and each ancestor of one (`a:b:c` has ancestors `a` and `a:b`), is a node whose total is the sum of the kept postings of it and its descendants. Nodes whose total is zero SHALL be omitted, together with their whole subtree. Siblings are sorted by segment name, bytewise. Each node is printed, parents before children, as the total right-aligned in 12 characters, two spaces, two spaces of indentation per level below the top (level 1 has none), and the node's last segment. After the nodes come a line of 12 `-` and the sum of all kept postings right-aligned in 12 characters. If no posting is kept, `balance` prints only the separator and `0.00` lines. A total wider than 12 characters is printed in full (no truncation), pushing the line right.

#### Scenario: basic
- **WHEN** the journal is
  ```
  2024-01-01 Opening
    assets:bank:checking  1000
    equity:opening
  2024-01-05 Groceries
    expenses:food  45.20
    assets:bank:checking
  ```
- **THEN** `run balance FILE` prints
  ```
        954.80  assets
        954.80    bank
        954.80      checking
     -1,000.00  equity
     -1,000.00    opening
         45.20  expenses
         45.20    food
  ------------
          0.00
  ```

### Requirement: LED-13 balance --depth
With `--depth N`, `balance` SHALL treat each posting to an account deeper than N levels as a posting to its ancestor at level N, before building the tree.

### Requirement: LED-14 balance --flat
With `--flat`, `balance` SHALL print one line per account (after `--depth` truncation) that has kept postings itself and a non-zero total, in bytewise order of full name: total right-aligned in 12 characters, two spaces, full account name; then the separator and grand total as usual. Ancestors without postings of their own are not printed.

### Requirement: LED-15 register
`register` SHALL print one line per kept posting, in processing order (LED-10), made of these columns joined by single spaces: the date; the description fitted to 20 characters; the account fitted to 24 characters; the amount right-aligned in 12 characters; the running total of the printed amounts so far right-aligned in 12 characters. To fit text to width W: if it has at most W characters it is padded on the right with spaces to W; otherwise it is its first W-2 characters followed by `..`. Characters are Unicode code points. Amount columns wider than 12 are printed in full.

#### Scenario: basic
- **WHEN** the journal is the LED-12 example
- **THEN** `run register FILE assets` prints
  ```
  2024-01-01 Opening              assets:bank:checking         1,000.00     1,000.00
  2024-01-05 Groceries            assets:bank:checking           -45.20       954.80
  ```

### Requirement: LED-16 accounts
`accounts` SHALL print the distinct full names of the accounts of the kept postings, sorted bytewise, one per line.

### Requirement: LED-17 check
`check` SHALL print `ok: T transactions, P postings` where T and P count the kept transactions (those with at least one kept posting) and kept postings, and exit with status 0. Every successful command exits with status 0.
