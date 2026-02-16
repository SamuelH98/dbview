# dbview

A zero-dependency SQLite `.db` file viewer for the terminal, written in C.

Parses the SQLite3 binary B-tree format directly — no `libsqlite3`, no external libraries, nothing but a C compiler.

```
  SQLite DB Viewer
  File      : mydata.db
  Page size : 4096 bytes
  Pages     : 3
  Tables    : 2

  Available tables:
    • products
    • orders

  Table: products  (root page 2)
  +----+----------+--------+-------+
  | id | name     | price  | stock |
  +====+==========+========+=======+
  | 1  | Laptop   | 999.99 | 50    |
  | 2  | Mouse    | 29.95  | 200   |
  | 3  | Keyboard | 79     | 150   |
  +----+----------+--------+-------+
  3 row(s)
```

## Features

- No external dependencies — only the C standard library
- Parses the SQLite3 binary format at the B-tree level
- Supports all SQLite column types: `INTEGER`, `REAL`, `TEXT`, `BLOB`, `NULL`
- Correctly handles `INTEGER PRIMARY KEY` (rowid aliases)
- Auto-sizes columns to fit content
- Lists all tables in a database, or targets a single one
- ANSI color output for easy readability

## Requirements

- GCC or Clang
- Any POSIX-compatible system (Linux, macOS, WSL)

## Build

```bash
gcc -O2 -o dbview dbview.c
```

Or with Clang:

```bash
clang -O2 -o dbview dbview.c
```

## Usage

```bash
# Display all tables in a database
./dbview mydata.db

# Display a specific table only
./dbview mydata.db tablename
```

### Examples

```bash
./dbview ~/music.db
./dbview ./app.db users
./dbview /var/db/store.db products
```

## Supported Types

| SQLite Type       | Displayed As          |
|-------------------|-----------------------|
| `INTEGER`         | Decimal number        |
| `INTEGER PRIMARY KEY` | Rowid value       |
| `REAL`            | Floating point (`%g`) |
| `TEXT`            | String                |
| `BLOB`            | Hex bytes             |
| `NULL`            | `NULL`                |

## Limitations

- Overflow pages are not followed — rows with very large values (>4KB) may show truncated data
- Maximum of 1000 rows displayed per table
- Maximum of 64 columns per table
- No support for encrypted databases (SQLCipher etc.)

## License

MIT