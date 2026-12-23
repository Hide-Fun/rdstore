# rdstore

**English** | [日本語](README.ja.md)

Store immutable snapshots of R objects in a local directory. Unchanged
blocks are shared across snapshots. A named view can be read independently.

**Experimental software.** Use trusted local stores and keep an independent
backup. Multiple snapshots can depend on a single block. Read the
[storage and integrity notes](#storage-and-integrity) before saving research data.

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
All backends read and write the same version 1 stores without migration.

| R option | Block processing |
| --- | --- |
| `options(rdstore.threads = 4L)` | Default, up to four background workers for independent blocks |
| `options(rdstore.threads = 1L)` | Native processing on the calling thread, with lower memory use |
| `options(rdstore.threads = 0L)` | R backend, also used when the native backend is unavailable |

Values from 2 to 8 set the worker limit for each operation. Workers own
their compression contexts and buffers. The calling thread handles all R
objects, view functions, serialization and index ordering. Consider one
worker when running many R processes concurrently.

### Choosing readers and writers

`R CMD INSTALL .` builds the Rust reader and writer on native builds
with a compatible `rustc` 1.77 or later on `PATH`. It uses the Rust standard
library directly and downloads no crates. If the compiler is missing,
too old, targets a different architecture or cannot compile the backend,
installation keeps C. Without the native dependencies, the package
uses R. The installation log reports both defaults.
To require Rust or leave it out, use one of these commands.

```sh
R CMD INSTALL --configure-args=--enable-rust .   # Fail if Rust is unavailable
R CMD INSTALL --configure-args=--disable-rust .  # Skip Rust
```

```r
options(rdstore.reader = "c")  # Use C even when Rust is installed
restored <- rd_read(store, "first")
options(rdstore.reader = "auto")
beta <- rd_read(store, "first", "beta")

options(rdstore.writer = "rust")  # Opt in for saves, including views
rd_save(fit, store, "second", views)
options(rdstore.writer = "auto")
```

The two options are independent. Both default to `"auto"`.

| Option | Automatic selection | Explicit selections |
| --- | --- | --- |
| `rdstore.reader` for `rd_read()` | **Rust**, then C, then R | `"rust"`, `"c"` |
| `rdstore.writer` for `rd_save()` | **C**, then R | `"rust"`, `"c"` |

Setting `rdstore.threads = 0L` selects R in automatic mode. Explicit
selections require the requested native backend and a positive worker
count. Errors propagate without retrying another backend. You can switch
writers between saves, including when the session cache is enabled.

Rust handles read-ahead, file reads, decoding and verification. Decoded
data is local to each read. On writes it checks cached files, hashes
blocks, skips existing files and compresses and publishes new ones.
It queues at most two owned blocks per worker.
Both native writers use the same R serializer, chunker, session cache,
BLAKE3 and Zstandard libraries and exclusive file publication primitive.
The R C API stays on the calling thread, outside Rust frames. The adapter
joins workers on normal return, errors and interrupts.

**Known check warning.** On macOS with R 4.6.0 and rustc 1.93.0,
`R CMD check --no-manual` reports a compiled-code warning for a reference
to `abort` in the Rust runtime linked into `librdstore_backend.a`.
The adapter handles unwinding panics and reports worker failures to R.
It cannot recover from a runtime abort. Use `--disable-rust` at installation
to omit the Rust runtime.

## Block boundaries after insertions and deletions

New stores use **content-defined chunking** by default. After a string
grows, a row is inserted or a label changes length, the writer can find
the same boundary in the unchanged suffix and share the blocks that
follow. This works on the serialized bytes of the full object and each
view, across R sessions and on all backends. It does not require
`rdstore.reuse`.

| `rdstore.chunking` option | Saves |
| --- | --- |
| `"auto"` (default) | Use the store's original policy. Older stores keep fixed boundaries. |
| `"content"` | Choose boundaries from the bytes in each run. |
| `"fixed"` | Use the original fixed block sizes. |

```r
options(rdstore.chunking = "content")
rd_save(fit, store, "next", views)
options(rdstore.chunking = "auto")
```

Creating a store with `"fixed"` makes fixed boundaries its default. New
content-defined stores have an empty file named `.rdstore-content-v1`.
Include it when copying the store. An existing `snapshots/` directory
without this marker selects fixed boundaries in automatic mode.
An override on an existing store applies while the option is set. It
does not rewrite snapshots or change the store's default. Both layouts
use v1 indexes and can coexist. Reading needs no option or marker.

The writer scores candidate positions in the second half of a 32 KiB
or 1 MiB window. The last block in a run can be shorter. The score only
selects boundaries. BLAKE3 still identifies each block. Resynchronization
distance depends on the data and the size of the edit. Boundary selection
can cost CPU time and produce more index entries. The first save after
switching layouts may share few blocks with earlier snapshots.

## Reusing unchanged arrays

For repeated saves in one R session with the native backend, enable
`rdstore.reuse` before the first save. It is **off by default**. A warm
cache can skip XDR conversion and hashing for unchanged array blocks.
The v1 files and the checks on read are the same with either setting.

```r
options(rdstore.reuse = TRUE)
fit$chains <- list(list(matrix(rnorm(2^21), ncol = 8)), list(rnorm(2^21)))
rd_save(fit, store, "draws", views)
fit$chains[[1]][[1]][1] <- 99
rd_save(fit, store, "updated", views)
options(rdstore.reuse = FALSE)
```

Eligibility depends on R's storage type. Each vector needs at least
**1 MiB of values**, excluding attributes. Names, classes and other
attributes can change independently of those values.

| Storage type | Minimum elements | Examples |
| --- | ---: | --- |
| Logical or integer | 262,144 | Masks, factor codes, sparse matrix indices |
| Double | 131,072 | Measurements, dates, matrix values |
| Complex | 65,536 | Fourier coefficients |
| Raw | 1,048,576 | Binary data |
| Character | Depends on byte lengths | Sample identifiers, text columns |

The cache follows list and expression elements, S4 slots and nonstructural
attributes up to 32 levels deep. This includes data-frame columns, nested
assays and user-defined classes. A vector's values come before its attributes.
Class, names, dimensions, dimension names, row names, time-series parameters
and comments are always serialized by R. The cache does not enter environments,
functions or pairlists. ALTREP objects use ordinary serialization, except
for base wrappers that R writes as ordinary vectors. Deferred character
conversions are left to R.

Each occurrence counts in traversal order toward a **64 MiB** payload budget.
Use `options(rdstore.reuse_mib = 256L)` to raise it (integer range 1–256).
A vector too large for the remaining budget is serialized along with its
attributes as usual. Replacing a nested attribute on a cache miss can require
a temporary copy of the containing atomic vector. Views are always recomputed
and saved independently.

Logical, integer and raw values share blocks of up to 32 KiB with metadata.
Double and complex values use separately aligned runs of blocks up to 1 MiB.
The session cache only reuses a key when the data and the range used to
choose the boundary match. A shifted payload may require re-encoding even
when the resulting blocks are already on disk.

For fixed-width values, the first save creates private copies of the blocks.
Later saves compare the current bytes with those copies, even if a column was changed
in place or arrays were reordered. A small sample helps choose a candidate.
Every reused block must match in full, including signed zeros and NaN
payloads. Short tails that share a block with metadata are re-encoded.
Missing files trigger normal processing of the affected array. For 64 or
more cached keys, up to four of the configured workers can check existing
file paths in parallel.

Allow memory for the cache in addition to the input and worker buffers.
Unchanged blocks can share storage across saves, as can consecutive equal
blocks within an array. A full replacement can temporarily require both
old and new copies. The first save can be slower, and even a one-element
change requires scanning the array. Only a successful save replaces the
cache. The next successful save with reuse disabled or the R backend
clears it.

### Character vectors

The 1 MiB minimum counts each element's original bytes plus its 8-byte
serialization header. Both `NA_character_` and `""` count as 8 bytes.
The budget also counts one reference per element (8 bytes on 64-bit R).
For example, 262,144 twelve-byte IDs need 5 MiB of records and 2 MiB of
references. R object overhead is extra. The cache can keep the immutable
strings alive after the original column is removed.

The cache compares all elements in groups of 4,096 using private copies
of the references. Replacing an element in place or changing its encoding
invalidates its group. R serializes new groups, and unchanged groups reuse
their records. Strings of at least 32 KiB supply their bytes directly.
A length change can require new hashes for subsequent groups. Fixed
boundaries can shift for the rest of the run. Content-defined boundaries
allow the writer to resume sharing once the boundaries line up again.

The timing and memory tables below were measured with fixed boundaries.

### Repeated saves of double matrices

Run `Rscript --vanilla inst/compare-blocks.R 64 7` with the matrix size
in MiB and the number of pairs. Each pair uses the same starting matrix in
an `lm` with two views. The script alternates the order, raises the budget
as needed, checks restoration and verifies that each edit adds one block.
Edits cover positions from the first through the last element.

Median elapsed milliseconds over seven pairs on Apple Silicon with R 4.6.0,
Zstandard 1.5.7 and four workers. The update includes R assignment, copying
and saving. Initial saves and cache setup are excluded. The OS file cache
was not controlled.

| Matrix | Unchanged off | Unchanged on | Update off | Update on |
| --- | ---: | ---: | ---: | ---: |
| 16 MiB | 12.24 | 2.31 | 13.02 | 5.32 |
| 64 MiB | 38.98 | 4.16 | 41.00 | 7.05 |
| 256 MiB | 156.42 | 11.24 | 164.24 | 16.64 |

Use `inst/compare-reuse.R` for coefficient updates and
`inst/compare-nested.R` for edits to four nested matrices. Pass
`4 5 replace` to the latter for five pairs replacing a whole 4 MiB matrix.

### Synthetic RNA-seq counts

Run `Rscript --vanilla inst/compare-counts.R 7 both` to compare the off and
on settings. Use `7 on` with each installed version to compare releases or
`3 rds` for Zstandard-compressed RDS files. The script requires Matrix,
S4Vectors and SummarizedExperiment. These packages are optional for rdstore.

The dense input contains 16,000 genes and 256 samples with integer counts.
The sparse input has 16,000 rows, 4,096 columns and 2% nonzero entries.
The experiment wraps that sparse matrix in a single assay. The edit changes
one dense count, one stored sparse value or one sample's batch label.
Editing and data generation are outside the timed intervals.

Median elapsed milliseconds on Apple Silicon, R 4.6.0, Zstandard 1.5.7
and four workers. Each cell compares `0ebc227` with the implementation
that introduced integer and sparse assay reuse, before the expansion to
five storage types.
Both versions used `rdstore.reuse = TRUE` in separate R processes over
seven pairs with alternating order. Each trial started with an empty
store and an empty cache. OS cache state was uncontrolled.

| Input | First save | Full read | Unchanged save | Save after edit |
| --- | ---: | ---: | ---: | ---: |
| Integer matrix | 142.26 → 135.87 | 18.38 → 17.95 | 15.47 → 5.59 | 15.15 → 5.38 |
| dgCMatrix | 61.72 → 61.02 | 15.70 → 15.73 | 13.29 → 4.10 | 14.09 → 6.93 |
| SummarizedExperiment | 61.96 → 58.49 | 16.81 → 16.86 | 14.21 → 4.83 | 14.52 → 4.68 |

The repeat saves account for the consistent gains. First-save differences
varied in both directions. Each edit added one block. Both versions
produced byte-identical indexes and compressed blocks for all three
snapshots. The RDS comparison uses three separate files per trial and
three trials. File lengths exclude filesystem overhead.

| Input | rdstore bytes | RDS bytes | RDS save after edit (ms) |
| --- | ---: | ---: | ---: |
| Integer matrix | 4,117,058 | 10,725,271 | 257.49 |
| dgCMatrix | 4,172,071 | 9,506,333 | 258.49 |
| SummarizedExperiment | 4,085,309 | 9,551,707 | 257.01 |

A separate memory comparison used four pairs of processes. The cache
retained private data after a successful save. Additional R heap use during
an unchanged save fell, while sampled process memory increased. The last
column includes native buffers, loaded packages and all test inputs. It
reports the median of each process's highest RSS sample during the three
saves of that input. Sampling can miss short peaks.

| Input | Cache held (MiB) | Extra R heap on unchanged save (MiB) | Sampled peak RSS (MiB) |
| --- | ---: | ---: | ---: |
| Integer matrix | 15.71 | 0.254 → 0.179 | 753.4 → 760.7 |
| dgCMatrix | 15.01 | 1.168 → 0.144 | 764.6 → 777.6 |
| SummarizedExperiment | 15.01 | 1.171 → 0.149 | 760.3 → 770.6 |

## Compatibility with `saveRDS()`

The compatibility target is the object restored by `readRDS()` after
`saveRDS()` with binary serialization version 3 and no `refhook`. Objects
outside the array cache still use R serialization. Read snapshots with
`rd_read()`. The `.rds` file in `snapshots/` contains the index only.

Run `Rscript --vanilla tests/rds.R` after installation. The test compares
the decompressed blocks in order with the bytes written by `saveRDS()` to
a binary connection. It also compares full and view reads with `readRDS()`,
including shared references, cycles, closures and delayed bindings.
It covers the R backend and each installed native writer and reader, including
snapshots written by the R backend. Native cases use one and four workers
and two successive saves with reuse enabled. Cases for data.table, Matrix
and SummarizedExperiment run when installed. `tests/writers.R` compares
the compressed files, v1 indexes and counters from independent C and Rust
stores, switches writers with a warm cache and checks failure recovery.

## Storage and integrity

The full object and each view use R's XDR serialization version 3. Runs of
writes of at least 32 KiB use blocks up to 1 MiB. Other runs use blocks up
to 32 KiB. Each block in `blocks/` is named by the BLAKE3 hash of its raw
bytes. Only new blocks are compressed with Zstandard. The index in
`snapshots/` is published last. An existing snapshot ID cannot be replaced.
On macOS the writer uses an exclusive rename where supported. Otherwise
it publishes completed files with hard links. Both paths preserve the
same v1 files and block sharing, even for one-block snapshots.

Each block has its own hash, Zstandard frame and file. For parallel reads
of at least 64 blocks, both native readers check the first eight. If each
is at most 64 KiB, Rust allows up to two outstanding requests per worker
and shares repeated IDs within the read window. C can pair two blocks per
request and skips IDs repeated within the previous three positions.
A larger block returns both readers to one block at a time per worker.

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

### C and Rust reads

Run `Rscript --vanilla inst/compare-readers.R 4` with a Rust-enabled build.
The argument sets the same worker limit for both readers.
Each input is saved once to a new content-defined store. The script warms
each reader twice, alternates their order in each pair and verifies each
restored object outside the timer. Timings cover the entire `rd_read()`
call, including the index, block checks and object restoration. Both
readers use the calling thread for fewer than four blocks.

Apple Silicon, macOS, R 4.6.0, rustc 1.93.0, Zstandard 1.5.7, four workers,
warm file cache. Cells show **C → Rust median milliseconds (C / Rust)**.
A ratio above 1 favors Rust. Ratios use unrounded times. Sizes count the
uncompressed serialized payload, including an eight-byte header for each
eight-byte string ID. Numeric inputs are normal random doubles or integers
sampled uniformly from 1 to 10,000.

| Payload | Pairs | Doubles | Integers | String IDs |
| --- | ---: | ---: | ---: | ---: |
| 1 KiB | 80 | 0.101 → 0.101 (1.000×) | — | — |
| 4 KiB | 80 | 0.111 → 0.111 (0.997×) | — | — |
| 8 KiB | 80 | 0.119 → 0.120 (0.990×) | — | — |
| 16 KiB | 80 | 0.140 → 0.142 (0.989×) | 0.142 → 0.143 (0.994×) | 0.170 → 0.171 (0.997×) |
| 24 KiB | 80 | 0.156 → 0.158 (0.988×) | — | — |
| 32 KiB | 80 | 0.190 → 0.184 (1.032×) | 0.202 → 0.201 (1.005×) | 0.258 → 0.259 (0.996×) |
| 40 KiB | 80 | 0.202 → 0.200 (1.010×) | — | — |
| 48 KiB | 80 | 0.216 → 0.216 (0.998×) | — | — |
| 56 KiB | 80 | 0.238 → 0.238 (1.002×) | — | — |
| 64 KiB | 80 | 0.272 → 0.272 (1.001×) | 0.304 → 0.303 (1.005×) | 0.419 → 0.420 (0.999×) |
| 80 KiB | 80 | 0.305 → 0.303 (1.006×) | — | — |
| 96 KiB | 80 | 0.330 → 0.328 (1.009×) | — | — |
| 112 KiB | 80 | 0.360 → 0.360 (1.000×) | — | — |
| 128 KiB | 80 | 0.409 → 0.412 (0.994×) | 0.386 → 0.401 (0.963×) | 0.653 → 0.679 (0.960×) |
| 192 KiB | 80 | 0.551 → 0.552 (0.997×) | — | — |
| 256 KiB | 80 | 0.700 → 0.702 (0.998×) | 0.518 → 0.538 (0.964×) | 1.173 → 1.190 (0.986×) |
| 512 KiB | 40 | 1.407 → 1.411 (0.997×) | — | — |
| 1 MiB | 40 | 2.635 → 2.634 (1.000×) | 1.647 → 1.674 (0.984×) | 4.329 → 4.353 (0.995×) |
| 2 MiB | 24 | 3.032 → 3.128 (0.969×) | — | — |
| 4 MiB | 24 | 4.244 → 4.284 (0.991×) | 4.281 → 4.055 (1.056×) | 19.827 → 19.876 (0.998×) |
| 16 MiB | 14 | 12.448 → 12.503 (0.996×) | 15.669 → 15.059 (1.041×) | 71.789 → 72.616 (0.989×) |
| 64 MiB | 10 | 44.747 → 44.896 (0.997×) | — | — |

Two more inputs used 80 pairs each. One integer took 0.100 → 0.100 ms
(0.996×), and `mtcars` took 0.118 → 0.118 ms (0.996×). Across 2,548
pairs, all reads matched their inputs. In 33 of 40 cases the median Rust
time was within 2% of C. Rust shortened 4 and 16 MiB integer reads by
5.3% and 3.9% respectively. These results depend on the data and machine.

### Small objects

Run `Rscript --vanilla inst/compare-small.R 51` to compare the defaults
with no views. Each trial changes one value, saves the same input to a
new RDS file, a new store and an existing store, then measures a second
save to the existing store under a new ID. The script alternates the order
of the three destinations. It checks restoration and block counts outside
the timed intervals.

Median milliseconds over 51 trials on Apple Silicon, macOS, R 4.6.0 and
Zstandard 1.5.7. The rdstore columns show `121604b` → the small-object
optimization, measured in separate processes. The `saveRDS()` column
comes from the latter process. The OS file cache was uncontrolled.

| Input | Default `saveRDS()` | New store | Existing, one change | Existing, unchanged |
| --- | ---: | ---: | ---: | ---: |
| One integer | 0.120 | 2.448 → 0.765 | 1.709 → 0.481 | 1.181 → 0.293 |
| `mtcars` | 0.226 | 2.396 → 0.718 | 1.668 → 0.444 | 1.161 → 0.254 |
| 2,048 random doubles | 0.472 | 2.547 → 0.888 | 1.840 → 0.617 | 1.173 → 0.273 |

An unchanged save adds only the index. A change here adds one block and
the index. A new store also needs directories and a policy marker. These
filesystem costs can dominate the time for tiny objects.

### Model with a 16 MiB matrix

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
of missing, damaged or excessive data. Run `tests/reuse.R`, `tests/counts.R`
`tests/strings.R` and `tests/chunking.R` with the same command for cache,
count matrix, character vector and boundary tests.

## License

rdstore is distributed under the [MIT License](LICENSE.md).
The bundled [BLAKE3 sources](src/blake3/README.md) retain their
[CC0 1.0 dedication](src/blake3/LICENSE_CC0).
