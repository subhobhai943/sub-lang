# SUB Standard Library

```coffee
import "math"
import "arrays"
import "strings"
import "io"
import "path"
import "format"
import "testing"
import "encoding"
import "collections"
import "stats"
import "random"
import "datetime"
import "csv"
import "url"
import "glob"
import "cli"
import "bits"
import "vec"
import "ini"
```

The portable modules above are written in SUB and produce identical output
through all the backends (verified by `tests/conformance/19_stdlib.sb`,
`20_stdlib_tour.sb`, `23_stdlib_strings.sb`, and `27_stdlib_extended.sb`). The
package-manager modules described below are currently interpreter-oriented and
compiled backends refuse their unsupported dynamic/system operations explicitly.

The interpreter also provides the system layer needed by a future package
manager: `read_file`, `write_file`, `append_file`, `file_exists`, `is_dir`,
`mkdir`, `list_dir`, `remove`, `rename`, `env`, `args`, `exit`, and `exec`.
`exec(command)` invokes a shell and returns an object with `code` and `out`;
callers must not interpolate untrusted input into the command.

## json

`json_parse(text)` accepts JSON objects, arrays, strings, integers, floats,
booleans, and null. `json_stringify(value)` emits compact JSON. Invalid input
reports the byte position and exits with status 70. Unicode escapes above ASCII
are rejected explicitly because SUB currently has no character-from-codepoint
primitive.

## hash

`sha256(text)` is a runtime builtin exposed by this module. It returns a
lowercase hexadecimal SHA-256 digest and is implemented by the interpreter and
C backend. It is verified against the empty-string and `"abc"` FIPS 180-4
vectors.

## semver

`semver_parse`, `semver_compare`, and `semver_satisfies` support exact,
`^`, `~`, `>=`, `<`, and comma-joined ranges. Invalid versions are runtime
errors with the offending input.

## fs

`read_lines`, `write_lines`, `copy_file`, `ensure_dir`, and `walk` build on the
system filesystem builtins. `remove_tree` is recursive only within its
explicitly guarded relative path and refuses `/`, `..`, absolute paths, and
parent traversal segments.

Archive extraction is not yet exposed as a builtin: the current runtime does
not include a safe, cross-platform tar/gzip library, and this implementation
does not shell out to `tar` on untrusted archive paths.

## tls

```coffee
import "tls"
```

TLS 1.2 / 1.3 server and client transport built on dynamically loaded OpenSSL
(`libssl.so.3` / `libssl.so.1.1` / `libssl.3.dylib`). Minimum TLS 1.2 is
enforced on both servers and clients, and client connections verify peer
certificates, SNI, and hostnames by default.

| | |
|---|---|
| `tls_is_ready()`, `tls_version()`, `tls_last_error()` | runtime availability and diagnostics |
| `tls_server_start(host, port, cert, key)` | bind a TLS 1.2+ server socket |
| `tls_mtls_server_start(host, port, cert, key, client_ca)` | bind a mutual-TLS (mTLS) server |
| `tls_accept(srv)`, `tls_port(srv)`, `tls_info(conn)` | accept handshakes and inspect protocol/cipher |
| `tls_client_connect(host, port)` | verified TLS client (system CA store) |
| `tls_client_connect_ca(host, port, ca_path)` | verified TLS client (custom PEM CA) |
| `tls_send(conn, data)`, `tls_recv(conn, max)`, `tls_close(h)` | encrypted stream I/O and graceful shutdown |

## https

```coffee
import "https"
```

HTTPS/1.1 backend server, Express-style routing, security headers, and verified
HTTPS client helpers built on `tls`. Works in both `subi` and `subc`.

| | |
|---|---|
| `https_listen(host, port, cert, key)` / `https_listen_mtls(...)` | start an HTTPS (or mTLS) server |
| `https_accept(srv)`, `https_read_request(conn)`, `https_close(h)` | accept and parse encrypted HTTP/1.1 requests |
| `https_ok`, `https_json`, `https_html`, `https_text`, `https_created` | responses with HSTS + nosniff + X-Frame-Options |
| `https_respond(conn, status, headers, body)` | custom headers with CRLF injection sanitization |
| `https_bad_request`, `https_unauthorized`, `https_forbidden`, `https_not_found` | JSON error responses |
| `https_route_matches(pattern, path)`, `https_route_param(pattern, path, name)` | `:param` route matching |
| `https_query_get`, `https_bearer_from_header`, `https_escape_html`, `https_escape_json` | request/auth/escaping helpers |
| `https_get`, `https_get_ca`, `https_post_json`, `https_post_json_ca`, `https_request` | verified HTTPS/1.1 client |

Run `examples/stdlib_tour.sb` to see the whole library working:

```console
$ subi examples/stdlib_tour.sb
$ sub  examples/stdlib_tour.sb rust    # or any other target
```

---

## How `import` finds a module

An import is resolved and spliced at parse time: the module is read, parsed,
and its top-level statements are inserted into your program. What each backend
compiles is one flat program, so a module's functions are ordinary functions
and its `let` is an ordinary global.

Search order:

1. **Next to the file doing the importing** — your own helpers work with no
   configuration.
2. **`$SUB_PATH`** — colon-separated (semicolon on Windows).
3. **`stdlib/` beside the executable** — how the release tarball is laid out.
4. **`../lib/sub/stdlib`** relative to the executable — for a prefix install.

The `.sb` extension is optional: `import "math"` and `import "math.sb"` are the
same. Importing one module twice splices it once, so two modules that both want
`strings` is fine. An import cycle is reported rather than followed.

A module that cannot be found lists every path it tried.

---

## math

```coffee
import "math"
```

| | |
|---|---|
| `PI`, `E`, `TAU` | constants |
| `sign(x)` | `-1`, `0` or `1` |
| `clamp(x, lo, hi)` | confine to a range |
| `is_even(n)`, `is_odd(n)` | parity |
| `gcd(a, b)`, `lcm(a, b)` | Euclid; negatives give a positive result |
| `factorial(n)` | `factorial(0)` is 1; overflows past 20 |
| `fib(n)` | `fib(0)` is 0 |
| `is_prime(n)` | trial division to the square root |
| `ipow(base, exp)` | integer power, for when the exponent is a value |
| `hypot(a, b)` | `sqrt(a² + b²)` |
| `deg_to_rad(d)`, `rad_to_deg(r)` | angle conversion |
| `close_to(a, b, tol)` | compare floats without `==` |
| `round_to(x, places)` | round to a number of decimal places |
| `sign_float(x)`, `clamp_float(x, lo, hi)` | float variants of `sign`/`clamp` |
| `modulo(a, b)` | named modulo; `a % b` is preferred |
| `cbrt(x)` | cube root; works for negative inputs |

No trigonometry or logarithms: there are no `sin`/`log`/`exp` builtins to build
them on, and a series expansion in SUB would risk producing a different last
digit on different backends — which the conformance suite would (rightly)
reject.

## arrays

```coffee
import "arrays"
```

| | |
|---|---|
| `sum_int(a)`, `sum_float(a)` | total |
| `product_int(a)` | product |
| `mean_float(a)` | mean; `0.0` for an empty array |
| `min_int(a)`, `max_int(a)`, `min_float(a)`, `max_float(a)` | extremes |
| `index_of_int(a, v)` | position, or `-1` |
| `has_int(a, v)`, `count_int(a, v)` | membership and tally |
| `reverse_int(a)` | reversed copy |
| `slice_int(a, start, stop)` | `[start, stop)`, bounds clipped |
| `concat_int(a, b)`, `repeat_int(v, n)` | build |
| `sorted_int(a)` | ascending copy; the input is left alone |
| `unique_int(a)` | distinct, in first-seen order |
| `is_sorted_int(a)` | check |

**Why `_int` and `_float` rather than one `sum`.** SUB has no generics, and
six of the ten backends must emit one concrete signature per function. A single
`sum()` returning an integer for one caller and a float for another does not
compile to Rust, Go, Java, Kotlin, Swift or C++. Splitting them is what makes
the library work everywhere rather than only under the interpreter.

## strings

```coffee
import "strings"
```

| | |
|---|---|
| `is_empty(s)`, `is_blank(s)` | emptiness |
| `repeat(s, n)` | `s` written `n` times |
| `eq_ignore_case(a, b)` | compare ignoring case |
| `pad_left(s, w, pad)`, `pad_right(s, w, pad)` | pad to a width; never truncates |
| `center(s, w, pad)` | centre, odd column to the right |
| `line(s, n)` | a separator |
| `find(s, needle)` | index of the first occurrence, or `-1` |
| `starts_with(s, prefix)`, `ends_with(s, suffix)` | edges |
| `count_of(s, needle)` | how many non-overlapping times it occurs |
| `strip_prefix(s, p)`, `strip_suffix(s, x)` | remove if present |
| `truncate(s, width, ellipsis)` | cut to a width, marking that it was cut |
| `reverse(s)` | reversed |
| `capitalize(s)` | first letter up, the rest down |
| `title(s)` | every space-separated word capitalized |
| `words(s)` | space-separated words, empties dropped |
| `lines(s)` | split on newlines |
| `replace_first(s, old, new)` | only the first occurrence |
| `is_alpha(s)`, `is_digit(s)` | character classes |
| `is_numeric(s)` | digits, dots and a leading minus |
| `snake_case(s)`, `camel_case(s)` | case conversion |
| `slugify(s)` | URL/file-safe slug |
| `escape_html(s)` | `&amp;`, `&lt;`, `&gt;`, quotes |
| `indent(s, n)` | indent every line |
| `is_palindrome(s)` | reads the same backwards |
| `common_prefix(a, b)`, `common_suffix(a, b)` | longest shared edges |

This module used to stop at the padding functions. SUB's character-level
builtins — `substring`, `char_at`, `contains`, `replace`, `split`, `join` —
were implemented in the interpreter and unmapped in every compiled backend, so
anything built on them ran under `subi` and failed to compile under `sub` and
`subc`. They are wired into all ten backends now, which is what the second
half of this table is built from.

## io

```coffee
import "io"
```

| | |
|---|---|
| `red(s)` … `cyan(s)`, `bold(s)`, `dim(s)` | ANSI colour |
| `info(m)`, `ok(m)`, `warn(m)`, `fail(m)` | labelled lines |
| `heading(title)` | title with a rule under it |
| `row(cells, width)` | one aligned table row |
| `rule(columns, width)` | a rule the width of such a table |
| `progress(current, total, width)` | text progress bar |
| `plain(s)` | strip ANSI escape sequences |

Printing itself is a builtin (`print`, `println`); this is the layer above.
The colours are ANSI escapes — a terminal renders them, a pipe gets the bytes,
so `plain(s)` strips them when something else will read the output.

## path

```coffee
import "path"
```

| | |
|---|---|
| `path_join(parts)` | join with `/`, empty segments skipped |
| `dirname(p)` | everything before the last `/` |
| `basename(p)` | everything after the last `/` |
| `extension(p)` | the extension including the dot |
| `stem(p)` | the file name without its extension |
| `is_absolute(p)` | starts with `/` |
| `normalize(p)` | collapse `//`, drop `/./` and trailing slashes |

## format

```coffee
import "format"
```

| | |
|---|---|
| `fmt(template, values)` | replace `{0}`, `{1}`, ... with `values[0]`, ... |
| `pad_number(n, width)` | zero-pad an integer to a width |
| `repeat_char(ch, n)` | a character repeated n times |
| `table_row(cells, widths)` | one table row with per-column widths |
| `table_rule(widths)` | a horizontal rule matching `table_row` |

## testing

```coffee
import "testing"
```

| | |
|---|---|
| `assert(condition, msg)` | abort if falsy |
| `assert_eq(a, b, msg)` | abort if `a != b` |
| `assert_ne(a, b, msg)` | abort if `a == b` |
| `assert_true(val, msg)`, `assert_false(val, msg)` | boolean asserts |
| `test(name)` | print a test header |
| `summary()` | print the pass/fail tally |

A program that imports this module is its own test suite. An assertion failure
aborts the program, so the exit code is the verdict — no external runner needed.

## encoding

```coffee
import "encoding"
```

| | |
|---|---|
| `ascii_code(c)`, `ascii_char(code)` | ASCII byte value ↔ single-character string (32..126 + `\t`/`\n`/`\r`) |
| `str_to_bytes(s)`, `bytes_to_str(bytes)` | ASCII string ↔ array of byte integers |
| `hex_encode(bytes)`, `hex_decode(s)` | byte array ↔ lowercase hex string |
| `hex_encode_str(s)`, `hex_decode_str(s)` | ASCII string ↔ lowercase hex string |
| `url_encode(s)`, `url_decode(s)` | percent-encode / decode for URLs (`+` ↔ space, `%HH` ↔ ASCII) |
| `base64_encode(bytes)`, `base64_decode(s)` | RFC 4648 standard Base64 over byte arrays |
| `base64_encode_str(s)`, `base64_decode_str(s)` | RFC 4648 standard Base64 over ASCII strings |
| `rot13(s)` | ROT13 letter substitution |

## collections

```coffee
import "collections"
```

| | |
|---|---|
| `set_union(a, b)`, `set_intersection(a, b)` | set algebra on arrays |
| `set_difference(a, b)`, `set_has(s, item)` | difference and membership |
| `peek(arr)`, `peek_front(arr)` | look without removing |

## stats

```coffee
import "stats"
```

| | |
|---|---|
| `sorted_float(a)` | ascending sorted copy of a float array |
| `median_float(a)`, `range_float(a)` | median and `max - min` |
| `variance_float(a)`, `std_dev_float(a)` | population variance and standard deviation |
| `sample_variance_float(a)`, `sample_std_dev_float(a)` | sample variance and standard deviation (Bessel-corrected) |
| `percentile_float(a, p)` | linear-interpolated percentile `p` in `[0.0, 100.0]` |
| `covariance_float(xs, ys)`, `correlation_float(xs, ys)` | population covariance and Pearson `r` |
| `linear_slope(xs, ys)`, `linear_intercept(xs, ys)` | ordinary least-squares line `y = m*x + b` |
| `normalize_float(a)`, `z_scores_float(a)` | min-max `[0, 1]` scaling and z-score standardization |
| `mode_int(a)`, `histogram_int(a, lo, hi, bins)` | most frequent int and equal-width bin counts |

## random

```coffee
import "random"
```

Deterministic Park-Miller MINSTD PRNG (`a = 48271, m = 2147483647`), producing
the exact same sequence on every backend.

| | |
|---|---|
| `rng_seed(seed)` | seed the global generator |
| `rng_next()` | next integer in `[1, 2147483646]` |
| `rng_float()` | uniform float in `[0.0, 1.0)` |
| `rng_int(lo, hi)` | uniform integer in inclusive `[lo, hi]` |
| `rng_bool()`, `rng_chance(prob)` | fair coin flip and Bernoulli trial |
| `rng_choice_int(a)`, `rng_choice_str(a)` | random element from an array |
| `rng_shuffle_int(a)`, `rng_shuffle_str(a)` | Fisher-Yates shuffled copy (non-mutating) |
| `rng_sample_int(a, k)` | sample up to `k` elements without replacement |

## datetime

```coffee
import "datetime"
```

Pure proleptic Gregorian calendar and duration arithmetic (deterministic across
all backends, no OS timezone or clock dependency).

| | |
|---|---|
| `is_leap_year(y)`, `days_in_month(y, m)`, `days_in_year(y)` | calendar predicates and lengths |
| `is_valid_date(y, m, d)`, `day_of_year(y, m, d)` | validation and 1-based ordinal day |
| `date_to_days(y, m, d)`, `days_to_date(days)` | days since Unix epoch `1970-01-01` ↔ `[y, m, d]` |
| `date_diff_days(y1, m1, d1, y2, m2, d2)` | signed days between two dates |
| `date_add_days(y, m, d, delta)` | add positive or negative days → `[y, m, d]` |
| `day_of_week(y, m, d)`, `day_name(dow)`, `month_name(m)` | weekday (`0 = Sunday`) and English names |
| `format_date(y, m, d)`, `format_time(h, m, s)` | ISO `"YYYY-MM-DD"` and `"HH:MM:SS"` |
| `format_duration(seconds)` | human-readable duration (`"1d 1h 1m 1s"`) |
| `parse_iso_date(s)` | parse `"YYYY-MM-DD"` → `[y, m, d]` (or `[]` if invalid) |

## csv

```coffee
import "csv"
```

| | |
|---|---|
| `csv_parse_line(line)` | parse one RFC-4180 CSV line (quotes, commas, `""` escapes) → `string[]` |
| `csv_escape_field(field)` | quote and escape a CSV field when needed |
| `csv_format_row(fields)` | format a `string[]` as an escaped CSV line |
| `csv_row_count(text)` | count non-empty rows (handles LF and CRLF) |
| `csv_get_cell(text, row, col)` | fetch cell at `(row, col)` or `""` |
| `csv_get_column(text, col)` | extract column `col` across all rows |
| `csv_find_column(header_line, name)` | find 0-based column index by header name, or `-1` |

## url

```coffee
import "url"
```

| | |
|---|---|
| `url_scheme(u)`, `url_authority(u)` | scheme and `host[:port]` authority |
| `url_host(u)`, `url_port(u)`, `url_path(u)` | hostname, port, and path |
| `url_query(u)`, `url_fragment(u)` | raw query string and `#fragment` |
| `query_get(q, key)`, `query_has(q, key)` | decoded query parameter lookup and presence |
| `query_keys(q)` | decoded parameter keys in order |
| `query_build(ks, vs)` | build URL-encoded `k1=v1&k2=v2` string |

## glob

```coffee
import "glob"
```

| | |
|---|---|
| `glob_match(pattern, text)` | match `*`, `?`, `[abc]`, `[a-z]`, `[!a-z]` wildcards |
| `glob_filter(pattern, items)` | return items matching `pattern` |
| `glob_any(pattern, items)`, `glob_count(pattern, items)` | existence check and match tally |

## cli

```coffee
import "cli"
```

| | |
|---|---|
| `cli_has_flag(argv, long_flag, short_flag)` | check `--flag` / `-f` before `--` |
| `cli_get_option(argv, name, default_val)` | read `--name val` or `--name=val` |
| `cli_get_int(argv, name, default_val)` | parse integer option with fallback |
| `cli_positionals(argv)`, `cli_command(argv)` | extract positional args (respecting `--`) and first subcommand |

## bits

```coffee
import "bits"
```

| | |
|---|---|
| `to_base(n, base)`, `from_base(s, base)` | base 2..36 integer formatting and parsing |
| `to_binary(n)`, `to_octal(n)`, `to_hex(n)` | base 2, 8, and 16 formatters |
| `from_binary(s)`, `from_octal(s)`, `from_hex(s)` | parse with optional `0b`/`0o`/`0x` prefix |
| `bit_and(a, b)`, `bit_or(a, b)`, `bit_xor(a, b)` | portable unsigned 32-bit bitwise logic |
| `bit_not32(a)`, `bit_shl32(a, n)`, `bit_shr32(a, n)` | unsigned 32-bit invert and shifts |
| `popcount(n)`, `is_power_of_two(n)` | bit count and power-of-two predicate |
| `djb2_hash(s)`, `fnv1a_32(s)` | unsigned 32-bit DJB2 and FNV-1a string hashes |
| `adler32(s)`, `crc32(s)` | RFC 1950 Adler-32 and IEEE 802.3 CRC-32 checksums |

## vec

```coffee
import "vec"
```

| | |
|---|---|
| `lerp(a, b, t)`, `inv_lerp(a, b, v)` | linear and inverse linear interpolation |
| `remap(v, in_lo, in_hi, out_lo, out_hi)` | map value between ranges |
| `smoothstep(edge0, edge1, x)` | Hermite smoothstep clamped to `[0, 1]` |
| `vec2(x, y)`, `vec2_add`, `vec2_sub`, `vec2_scale` | 2D vector construction and arithmetic |
| `vec2_dot`, `vec2_len`, `vec2_dist`, `vec2_norm` | 2D dot product, length, distance, unit vector |
| `vec3(x, y, z)`, `vec3_add`, `vec3_sub`, `vec3_scale` | 3D vector construction and arithmetic |
| `vec3_dot`, `vec3_cross`, `vec3_len`, `vec3_dist`, `vec3_norm` | 3D dot/cross product, length, distance, unit vector |

## ini

```coffee
import "ini"
```

| | |
|---|---|
| `env_parse_get(text, key, default_val)` | read `KEY=VALUE` (supports `#` comments, `export`, quotes) |
| `env_parse_has(text, key)`, `env_parse_keys(text)` | `.env` presence check and key listing |
| `ini_get(text, section, key, default_val)` | read `[section]` or top-level `""` key |
| `ini_has(text, section, key)`, `ini_sections(text)` | INI key presence and unique section list |

---

## Known limits

These are properties of the language and the backends, not of the library, and
each is why some obvious function is missing:

- **`str()` of an array** is interpreter-only; print arrays directly with
  `println(a)`.
- **No higher-order functions**, so no `map`/`filter`/`reduce`.
- **Portable character conversion is ASCII-only**: `encoding.ascii_code` and
  `encoding.ascii_char` handle printable ASCII (`32..126`) plus `\t`, `\n`,
  and `\r` via a lookup table so they work identically across all backends.

## Writing your own module

A module is a `.sb` file. Anything it declares at the top level — functions,
`let`, `const` — becomes visible to whatever imports it.

```coffee
# geometry.sb
const TAU_OVER_4 = 1.5707963267948966

fn area_of_circle(r: float): float {
    return 3.141592653589793 * r * r
}
```

```coffee
import "geometry"
println(area_of_circle(2.0))
```

Two things are worth doing, and the modules here do both:

**Annotate the types.** `fn pad_left(s: string, width: int, pad: string): string`
rather than bare parameters. The statically typed backends have to name a type
for every parameter and return; an annotation settles it, and an explicit type
is never overridden by inference. Array parameters cannot be annotated — SUB
has no `array` type keyword — and are inferred from use.

**Keep each function's types consistent.** One function, one signature.
