# rdstore

Store immutable snapshots of R objects in a local directory. Unchanged
blocks are shared across snapshots. A named view can be read independently.

```r
library(rdstore)
fit <- lm(mpg ~ wt + cyl, data = mtcars)
store <- tempfile()
views <- list(beta = coef, covariance = vcov)
rd_save(fit, store, "first", views)
rd_read(store, "first", "beta")
rd_info(store, "first")
restored <- rd_read(store, "first")
stopifnot(identical(fit, restored))
```

## Installation and worker settings

Run `R CMD INSTALL .` from the package root. The package needs R 4.5 or
later with Zstandard support, a C compiler, `digest` with BLAKE3 support,
and a filesystem that supports hard links.

On POSIX systems, installation enables the native backend when `pkg-config`
finds `libzstd` 1.4 or later and the compiler can link it. It uses the bundled
[BLAKE3 C implementation](src/blake3/README.md) and POSIX threads.
Otherwise, the package uses `digest` and R's Zstandard functions.
Both backends read and write the same version 1 stores without migration.

| R option | Block processing |
| --- | --- |
| `options(rdstore.threads = 4L)` | Default, up to four background workers for independent blocks |
| `options(rdstore.threads = 1L)` | Native processing on the calling thread, with lower memory use |
| `options(rdstore.threads = 0L)` | R backend, also used when the native backend is unavailable |

Values from 2 to 8 set the worker limit for each operation. Workers own
their compression contexts and buffers. The calling thread handles all R
objects, view functions, serialization and index ordering. Consider one
worker when running many R processes concurrently.

## Storage and integrity

The full object and each view use R's XDR serialization version 3. Runs of
writes of at least 32 KiB use blocks up to 1 MiB. Other runs use blocks up
to 32 KiB. Each block in `blocks/` is named by the BLAKE3 hash of its raw
bytes. Only new blocks are compressed with Zstandard. The index in
`snapshots/` is published last. An existing snapshot ID cannot be replaced.

Native workers can process two blocks of up to 64 KiB per request.
Each block still has its own hash, Zstandard frame and file. Parallel reads
of at least 64 blocks sample the first eight. If all eight are small,
read-ahead skips IDs repeated within the previous three positions and
reuses their verified bytes. A larger frame switches the rest of the
stream back to single-block requests.

Use pure view functions. Large views may increase storage and peak memory.
Reading an item outside the saved views requires a full restore. Environment
identity is not preserved between separate streams. As with RDS, restored
external pointers and live connections may be unusable.

Use trusted local stores only. Readers verify decoded bytes before use and
may reuse a verified block within the same read. Writers do not revalidate
existing blocks. Never delete individual blocks or use this prototype as the
only copy of research data. Interrupted writes can leave orphan blocks.
Garbage collection and power-loss recovery are not implemented. Every save
scans the entire object. Insertions and widespread changes can limit reuse.

## Example timings

Run `Rscript --vanilla inst/compare.R 5` after installing the package.
An optional second argument selects the worker setting. The script prints
the active backend. Each trial starts with a fresh store and uses an
`mtcars` linear model with a 16 MiB matrix of random doubles and two views.
The delta changes one matrix element.

Median elapsed milliseconds across five trials on Apple Silicon with
R 4.6.0 and Zstandard 1.5.7. The OS file cache was not controlled.
Each coefficient time for rdstore averages 20 reads including the index.

| Method | First save | Full read | One change | Unchanged | Coefficients |
| --- | ---: | ---: | ---: | ---: | ---: |
| RDS zstd | 36.5 | 28.3 | | | 28.33 |
| rdstore before native processing (`8baaf6a`) | 70.4 | 52.1 | 35.0 | 31.7 | 0.70 |
| rdstore, four workers | 17.3 | 14.9 | 12.0 | 11.0 | 0.66 |

The first snapshot added 16,107,872 bytes versus 16,082,701 bytes for RDS.
The changed snapshot added 1,008,212 bytes and the unchanged snapshot added
1,632 bytes for its index. The coefficient block occupied 125 bytes.
These are file lengths. Physical writes and performance on other workloads
can differ.

Run `Rscript --vanilla tests/roundtrip.R` to check cross-backend reuse,
snapshot and view restoration, shared and cyclic references, and rejection
of missing, damaged or excessive data.
