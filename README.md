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
| `options(rdstore.threads = 1L)` | Serial block processing in the Rust helper or on the calling thread in C |
| `options(rdstore.threads = 0L)` | R backend, also used when the native backend is unavailable |

Values from 2 to 8 set the worker limit for each operation. Workers own
their compression contexts and buffers. The calling thread handles all R
objects, view functions, serialization and index ordering. Consider one
worker when running many R processes concurrently.

### Choosing readers and writers

**Reads and saves both prefer Rust.** On native builds with a compatible
`rustc` 1.77 or later on `PATH`, `R CMD INSTALL .` automatically builds
the Rust reader and writer. The package uses the Rust standard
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

options(rdstore.writer = "rust")  # Require Rust for saves, including views
rd_save(fit, store, "second", views)
options(rdstore.writer = "auto")
```

The two options are independent. Both default to `"auto"`.

| Option | Automatic selection | Explicit selections |
| --- | --- | --- |
| `rdstore.reader` for `rd_read()` | **Rust**, then C, then R | `"rust"`, `"c"` |
| `rdstore.writer` for `rd_save()` | **Rust**, then C, then R | `"rust"`, `"c"` |

Setting `rdstore.threads = 0L` selects R in automatic mode. Explicit
selections require the requested native backend and a positive worker
count. Errors propagate without retrying another backend. You can switch
writers between saves, including when the session cache is enabled.

### Rust worker process

The first Rust operation starts a private `bin/rdstore-worker` executable.
The R session reuses it across stores, reads, saves and views. It exits
when the namespace unloads or R closes. A forked R session starts its own
helper on demand. Only the helper links the Rust runtime. If it terminates
during a request, R reports an error and the next call can start a new
helper. If the helper cannot be started at backend selection time,
`"auto"` can still choose C. The R process publishes an index only after
the helper acknowledges all blocks. A failed save can leave unreferenced
blocks.

The helper uses Rust standard library threads. R passes the open block
directory through a private Unix socket. Two shared buffers (about 4 MiB
total) overlap block processing with R serialization and restoration.
If anonymous shared memory is unavailable, the mapping uses a private
file in R's temporary directory, unlinked immediately after creation.
The first call includes process startup. The cost of communication is
most apparent for small objects. Set `rdstore.reader` and `rdstore.writer`
to `"c"` to keep native processing within R.

Rust handles read-ahead, file reads, decoding and verification. Decoded
data is local to each read. On writes it checks cached files, hashes
blocks, skips existing files and compresses and publishes new ones.
It queues at most two owned blocks per worker.
Both native writers use the same R serializer, chunker, session cache,
BLAKE3 and Zstandard libraries and exclusive file publication primitive.
Only the R process calls the R C API. The helper joins its threads at
the end of each stream. R discards incomplete sessions on interruption.

For a final write of up to 64 KiB with no outstanding blocks, the helper
checks for a reusable prefix and can process the last block directly in
shared memory. It can still start threads when multiple blocks may need
writing. Native builds read uncompressed XDR indexes up to 8 KiB into
memory for R to decode. Larger and compressed indexes use `readRDS()`.
Each read reopens the index and verifies the requested blocks.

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

### Cost of isolating the Rust runtime

Median milliseconds for Rust **in R (`fca17fa`) → in the first helper
(`50adb04`)**, measured on Apple Silicon with macOS, R 4.6.0,
rustc 1.93.0, Zstandard 1.5.7 and
four workers. We alternated which version ran first in each pair of
fresh R sessions. Timing the first call separately, including automatic
backend selection and process startup, saving `mtcars` took 1.395 → 3.554 ms
and reading it took 0.471 → 2.910 ms (six pairs per operation).

After startup, we measured 12 pairs of sessions with 16 trials for
`mtcars` and one per large input in each session. The table uses
content-defined boundaries, no views and no session cache. The first save
creates a store. Resaves are unchanged or replace one value.
The read column uses the median of full reads of each trial's snapshots.
Restored values, index digests and new block counts matched in every pair.

| Input | New store | Unchanged | One edit | Read |
| --- | ---: | ---: | ---: | ---: |
| `mtcars` | 0.677 → 0.770 | 0.242 → 0.290 | 0.394 → 0.461 | 0.139 → 0.180 |
| Double 16 MiB | 17.404 → 17.077 | 14.417 → 14.290 | 14.451 → 14.355 | 12.927 → 11.797 |
| Integer 4 MiB | 20.577 → 22.369 | 4.951 → 4.668 | 5.244 → 4.753 | 4.397 → 4.412 |
| String IDs 4 MiB | 16.237 → 17.032 | 13.811 → 13.694 | 13.705 → 13.337 | 20.441 → 19.587 |

With a warm session cache (`rdstore.reuse = TRUE`), unchanged saves of
the three vectors took 1.187 → 1.384, 0.952 → 1.050 and 1.270 → 1.378 ms,
respectively. Results vary with the machine and workload.

### C and Rust saves

The following C versus Rust tables predate process isolation. Running
the scripts on the current package includes helper communication.

Run `Rscript --vanilla inst/compare-writers.R 4` after installing with
Rust. This comparison uses the same inputs as the read benchmark below.
Each pair uses independent new stores, the same object and the same worker
limit. The script alternates which writer goes first. It times the complete
`rd_save()` call with content-defined boundaries and no views. The first
save includes store creation. The next two use new IDs in the same store,
first unchanged, then with one replacement near the middle. Input
generation, edits and checks are outside the timer. All restored values,
index bytes and save counters matched across writers.

Apple Silicon, macOS, R 4.6.0, rustc 1.93.0, Zstandard 1.5.7, four workers.
Cells show **C → Rust median milliseconds (C / Rust)**. A ratio above 1
favors Rust. Ratios use unrounded times. For the 40 inputs (914 pairs),
the median of the per-input ratios was **0.996×** for first saves,
**0.982×** for unchanged saves and **0.985×** for one edit. The OS file
cache was uncontrolled. Large inputs have fewer pairs to limit disk writes.
For example, first saves of 64 MiB doubles ranged from 59.9 to 101.8 ms
in C and 75.9 to 93.4 ms in Rust over just four pairs.

<details>
<summary>All 40 inputs with the default session cache setting (off)</summary>

| Input | Pairs | First save | Unchanged | One edit |
| --- | ---: | ---: | ---: | ---: |
| One integer | 32 | 0.745 → 0.767 (0.971×) | 0.269 → 0.278 (0.966×) | 0.422 → 0.429 (0.984×) |
| `mtcars` | 32 | 0.714 → 0.762 (0.937×) | 0.261 → 0.267 (0.977×) | 0.412 → 0.418 (0.986×) |
| Double 1 KiB | 32 | 0.709 → 0.696 (1.018×) | 0.253 → 0.268 (0.944×) | 0.411 → 0.443 (0.929×) |
| Double 4 KiB | 32 | 0.729 → 0.790 (0.923×) | 0.251 → 0.261 (0.962×) | 0.396 → 0.467 (0.849×) |
| Double 8 KiB | 32 | 0.702 → 0.806 (0.871×) | 0.266 → 0.276 (0.962×) | 0.437 → 0.440 (0.992×) |
| Double 16 KiB | 32 | 0.857 → 0.829 (1.034×) | 0.291 → 0.272 (1.070×) | 0.551 → 0.494 (1.114×) |
| Double 24 KiB | 32 | 0.787 → 0.779 (1.010×) | 0.293 → 0.283 (1.035×) | 0.453 → 0.463 (0.980×) |
| Double 32 KiB | 32 | 0.882 → 0.928 (0.951×) | 0.360 → 0.393 (0.918×) | 0.612 → 0.633 (0.967×) |
| Double 40 KiB | 32 | 0.911 → 0.941 (0.969×) | 0.385 → 0.399 (0.965×) | 0.614 → 0.614 (1.001×) |
| Double 48 KiB | 32 | 0.928 → 0.948 (0.979×) | 0.386 → 0.394 (0.979×) | 0.611 → 0.609 (1.003×) |
| Double 56 KiB | 32 | 0.960 → 1.003 (0.957×) | 0.403 → 0.415 (0.972×) | 0.627 → 0.636 (0.986×) |
| Double 64 KiB | 32 | 1.069 → 1.037 (1.031×) | 0.434 → 0.443 (0.982×) | 0.664 → 0.690 (0.963×) |
| Double 80 KiB | 32 | 1.083 → 1.081 (1.002×) | 0.454 → 0.453 (1.002×) | 0.692 → 0.719 (0.962×) |
| Double 96 KiB | 32 | 1.073 → 1.088 (0.987×) | 0.465 → 0.478 (0.973×) | 0.718 → 0.751 (0.955×) |
| Double 112 KiB | 32 | 1.101 → 1.106 (0.996×) | 0.495 → 0.504 (0.983×) | 0.757 → 0.777 (0.974×) |
| Double 128 KiB | 20 | 1.173 → 1.240 (0.945×) | 0.549 → 0.558 (0.982×) | 0.847 → 0.932 (0.910×) |
| Double 192 KiB | 20 | 1.337 → 1.347 (0.992×) | 0.648 → 0.621 (1.044×) | 1.045 → 1.060 (0.986×) |
| Double 256 KiB | 20 | 1.468 → 1.446 (1.015×) | 0.685 → 0.693 (0.989×) | 1.164 → 1.130 (1.030×) |
| Double 512 KiB | 12 | 2.562 → 2.649 (0.967×) | 1.300 → 1.310 (0.992×) | 2.305 → 2.455 (0.939×) |
| Double 1 MiB | 12 | 4.250 → 4.466 (0.952×) | 1.936 → 2.071 (0.935×) | 4.069 → 4.002 (1.017×) |
| Double 2 MiB | 8 | 5.306 → 4.976 (1.066×) | 3.172 → 2.977 (1.066×) | 4.869 → 4.871 (1.000×) |
| Double 4 MiB | 8 | 7.990 → 7.430 (1.075×) | 5.221 → 5.052 (1.033×) | 6.792 → 6.038 (1.125×) |
| Double 16 MiB | 6 | 24.571 → 23.710 (1.036×) | 19.341 → 18.862 (1.025×) | 19.579 → 17.450 (1.122×) |
| Double 64 MiB | 4 | 74.089 → 83.947 (0.883×) | 71.363 → 77.338 (0.923×) | 62.431 → 68.774 (0.908×) |
| Integer 16 KiB | 32 | 1.248 → 1.254 (0.995×) | 0.383 → 0.385 (0.997×) | 0.809 → 0.803 (1.007×) |
| Integer 32 KiB | 32 | 2.051 → 2.069 (0.991×) | 0.691 → 0.718 (0.963×) | 1.428 → 1.552 (0.920×) |
| Integer 64 KiB | 32 | 1.924 → 1.997 (0.963×) | 0.713 → 0.729 (0.978×) | 1.182 → 1.137 (1.040×) |
| Integer 128 KiB | 20 | 2.557 → 2.370 (1.079×) | 0.784 → 0.766 (1.024×) | 1.148 → 1.120 (1.025×) |
| Integer 256 KiB | 20 | 2.645 → 2.654 (0.997×) | 0.764 → 0.798 (0.958×) | 1.044 → 1.097 (0.952×) |
| Integer 1 MiB | 12 | 8.443 → 8.357 (1.010×) | 1.607 → 1.724 (0.932×) | 1.967 → 1.981 (0.993×) |
| Integer 4 MiB | 8 | 24.310 → 24.470 (0.993×) | 4.459 → 4.799 (0.929×) | 4.821 → 5.191 (0.929×) |
| Integer 16 MiB | 6 | 116.950 → 113.414 (1.031×) | 19.167 → 21.876 (0.876×) | 17.099 → 20.020 (0.854×) |
| String IDs 16 KiB | 32 | 0.774 → 0.736 (1.052×) | 0.315 → 0.298 (1.057×) | 0.481 → 0.452 (1.065×) |
| String IDs 32 KiB | 32 | 0.965 → 0.954 (1.013×) | 0.416 → 0.424 (0.980×) | 0.610 → 0.620 (0.983×) |
| String IDs 64 KiB | 32 | 1.159 → 1.256 (0.923×) | 0.561 → 0.564 (0.995×) | 0.746 → 0.740 (1.009×) |
| String IDs 128 KiB | 20 | 1.776 → 1.622 (1.095×) | 0.841 → 0.799 (1.052×) | 1.011 → 0.877 (1.152×) |
| String IDs 256 KiB | 20 | 2.069 → 2.012 (1.029×) | 1.207 → 1.209 (0.999×) | 1.220 → 1.193 (1.023×) |
| String IDs 1 MiB | 12 | 5.326 → 4.920 (1.082×) | 3.802 → 3.825 (0.994×) | 3.759 → 3.832 (0.981×) |
| String IDs 4 MiB | 8 | 18.060 → 16.788 (1.076×) | 13.711 → 13.784 (0.995×) | 13.462 → 13.683 (0.984×) |
| String IDs 16 MiB | 6 | 67.017 → 63.956 (1.048×) | 52.433 → 53.158 (0.986×) | 52.360 → 53.427 (0.980×) |

</details>

For inputs of at least 1 MiB the script also saves the original input
again with `rdstore.reuse = TRUE` to prime the cache outside the reported
timings. A second replacement at the same position uses a different value
to require a fresh block. Across these 11 inputs (90 pairs), median ratios
were **0.960×** unchanged and **0.975×** with one edit.

<details>
<summary>All 11 inputs with a warm session cache</summary>

| Input | Pairs | Unchanged | One edit |
| --- | ---: | ---: | ---: |
| Double 1 MiB | 12 | 0.716 → 0.748 (0.956×) | 3.431 → 3.520 (0.975×) |
| Double 2 MiB | 8 | 0.748 → 0.792 (0.944×) | 3.731 → 3.631 (1.028×) |
| Double 4 MiB | 8 | 0.825 → 0.675 (1.221×) | 4.255 → 4.469 (0.952×) |
| Double 16 MiB | 6 | 1.394 → 1.352 (1.031×) | 5.540 → 5.350 (1.036×) |
| Double 64 MiB | 4 | 2.707 → 3.026 (0.895×) | 4.943 → 5.434 (0.910×) |
| Integer 1 MiB | 12 | 0.811 → 0.893 (0.907×) | 1.379 → 1.368 (1.008×) |
| Integer 4 MiB | 8 | 1.167 → 1.136 (1.027×) | 1.461 → 1.506 (0.970×) |
| Integer 16 MiB | 6 | 2.490 → 2.405 (1.035×) | 2.609 → 2.651 (0.984×) |
| String IDs 1 MiB | 12 | 0.847 → 0.884 (0.958×) | 1.374 → 1.431 (0.960×) |
| String IDs 4 MiB | 8 | 1.346 → 1.366 (0.985×) | 1.776 → 1.728 (1.028×) |
| String IDs 16 MiB | 6 | 3.196 → 3.329 (0.960×) | 3.416 → 3.511 (0.973×) |

</details>

#### Repeated saves of the two largest numeric inputs

`Rscript --vanilla inst/compare-writers.R 4 40` runs 40 more pairs per
input. For each input it saves the original once, hard-links the immutable
seed files into a second store and keeps subsequent writes separate.
Each edit uses a new value. All checks passed. The last column gives
the middle 50% of paired time changes, `100 × (Rust / C − 1)`.

| Input | Cache | Operation | C → Rust (ms, C / Rust) | Rust faster | Paired change |
| --- | --- | --- | ---: | ---: | ---: |
| Double 64 MiB | Off | Unchanged | 54.191 → 54.517 (0.994×) | 17/40 | −3.4% to +6.1% |
| Double 64 MiB | Off | One edit | 54.015 → 53.400 (1.012×) | 21/40 | −3.7% to +3.0% |
| Integer 16 MiB | Off | Unchanged | 18.290 → 18.654 (0.981×) | 13/40 | −1.1% to +7.7% |
| Integer 16 MiB | Off | One edit | 18.100 → 18.354 (0.986×) | 12/40 | −1.4% to +6.7% |
| Double 64 MiB | Warm | Unchanged | 2.892 → 2.859 (1.011×) | 19/40 | −3.9% to +3.6% |
| Double 64 MiB | Warm | One edit | 4.915 → 5.015 (0.980×) | 18/40 | −2.3% to +7.0% |
| Integer 16 MiB | Warm | Unchanged | 4.133 → 4.341 (0.952×) | 17/40 | −5.4% to +8.5% |
| Integer 16 MiB | Warm | One edit | 4.313 → 4.397 (0.981×) | 19/40 | −9.3% to +9.6% |

With the session cache off, the 8–17% Rust slowdown seen immediately
after store creation did not persist. Median times differed by at most
2% in these repeated saves. C was faster in 27 of 40 unchanged and 28
of 40 edited integer saves. This follow-up excludes first saves.

### C and Rust reads

Run `Rscript --vanilla inst/compare-readers.R 4` with a Rust-enabled build.
The argument sets the same worker limit for both readers.
Each input is saved once to a new content-defined store. The script warms
each reader twice, alternates their order in each pair and verifies each
restored object outside the timer. Timings cover the entire `rd_read()`
call, including the index, block checks and object restoration. Both
readers process fewer than four blocks serially.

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

Run `Rscript --vanilla inst/compare-small.R 51` for the installed version.
Each trial changes one value and saves it to an RDS file, a new store and
an existing store. It saves the same value again to the existing store
under a new ID, then reads the RDS file and the edited snapshot.
The script varies the order of writes and reads and checks restored
values and new block counts outside the timers.

The table shows median milliseconds for **the first isolated Rust backend
(`50adb04`) → the optimized backend (`287ded7`)**. Each input ran eight times in each
of 12 pairs of fresh R sessions (96 trials per version) after startup.
The versions alternated which ran first. Both used four workers,
content-defined boundaries, no views and no session cache. RDS times use
the defaults in the optimized version's sessions. The machine ran macOS
on Apple Silicon, R 4.6.0, rustc 1.93.0 and Zstandard 1.5.7.
The OS file cache was uncontrolled.

| Input | `saveRDS()` | New store | One edit | Unchanged | `readRDS()` | `rd_read()` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| One integer | 0.120 | 0.786 → 0.752 | 0.499 → 0.467 | 0.318 → 0.275 | 0.059 | 0.209 → 0.110 |
| `mtcars` | 0.264 | 0.825 → 0.791 | 0.534 → 0.485 | 0.333 → 0.287 | 0.095 | 0.231 → 0.130 |
| Random doubles, 16 KiB | 0.421 | 0.862 → 0.818 | 0.564 → 0.531 | 0.337 → 0.301 | 0.117 | 0.257 → 0.151 |
| Random doubles, 32 KiB | 0.829 | 1.005 → 0.952 | 0.692 → 0.582 | 0.436 → 0.326 | 0.168 | 0.321 → 0.212 |

Reads were faster in all 12 session pairs for every input. New-store
saves varied more, improving in 7 to 9 pairs depending on the input.
The first operation still starts the helper. With `mtcars`, first saves
took 3.543 → 3.479 ms and first reads 3.110 → 3.012 ms (six pairs each).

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
