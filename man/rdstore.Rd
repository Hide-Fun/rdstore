\name{rdstore}
\alias{rd_save}
\alias{rd_read}
\alias{rd_info}
\title{Store immutable snapshots with independently readable views}
\description{Uses R serialization version 3, BLAKE3 and Zstandard. Use trusted local directories only.}
\usage{
rd_save(x, store, id, views = list())
rd_read(store, id, view = NULL)
rd_info(store, id)
}
\arguments{
\item{x}{Object suitable for R serialization.}
\item{store}{Directory on a filesystem supporting hard links.}
\item{id}{Unique snapshot name beginning with an ASCII letter or digit, followed by up to 99 ASCII letters, digits, dots, underscores or hyphens.}
\item{views}{Named list of pure functions of x. Each result is stored independently.}
\item{view}{Exact view name or NULL to restore the complete object.}
}
\details{
All backends use the same version 1 store. On POSIX systems, installation
enables native block processing if \code{pkg-config} finds \code{libzstd}
1.4 or later and the compiler can link it. Otherwise the package uses \pkg{digest} and R's built-in
Zstandard functions.

The default \code{options(rdstore.chunking = "auto")} selects
content-defined boundaries for new stores. The writer uses the serialized
bytes to find matching boundaries after insertions and deletions, for
the full object and each view. This works without the session cache.
It can increase CPU time and index size. The distance to a matching
boundary depends on the input.

New content-defined stores contain an empty \file{.rdstore-content-v1}
marker. Keep it when copying a store. Existing stores with a
\file{snapshots/} directory and no marker retain fixed boundaries.
Set \code{rdstore.chunking} to \code{"content"} or \code{"fixed"} to
choose a policy at creation or override an existing store's policy
while the option is set. Switching policies can reduce sharing on the
first save. Existing snapshots are untouched and both layouts use
the same reader.

Set \code{options(rdstore.threads = n)} to select block processing.
Use 0 for the R backend, 1 for serial native processing,
or 2 through 8 to limit the number of background workers per operation
(default 4). Each worker needs its own buffers. Only the calling thread
accesses R objects. Workers may complete out of order, but stored blocks
are indexed in serialization order. Each read verifies blocks before use.

The options \code{rdstore.reader} for \code{rd_read()} and
\code{rdstore.writer} for \code{rd_save()} apply independently to the
full object and its views. Both default to \code{"auto"}, which selects
the first available backend in order of preference (Rust, C, R).
Setting \code{rdstore.threads = 0L} selects R in automatic mode.
On POSIX systems with the native dependencies, a normal installation
builds the Rust reader and writer if rustc 1.77 or later is available
on \env{PATH} and can compile them. Use
\code{R CMD INSTALL --configure-args=--enable-rust .} to require Rust
or \code{R CMD INSTALL --configure-args=--disable-rust .} to omit it.

The first Rust operation starts a private \file{rdstore-worker} process.
If the helper cannot be launched at selection time, automatic mode uses C.
The R session reuses it for both reads and saves. The first call includes
process startup time. With one worker the helper processes blocks serially.
With multiple workers it uses Rust standard library threads. R handles
serialization and index publication. The processes exchange blocks in two
bounded shared buffers over a private local socket. If the helper stops
unexpectedly during a request, that operation fails and the next one
can start a new helper. A failed save can leave unreferenced blocks.
The helper closes on namespace unload or R session exit.

Set either option to \code{"rust"} or \code{"c"} to require that backend,
for example \code{options(rdstore.writer = "rust")}. Explicit choices
require a positive worker count and an available native backend.
An unavailable writer fails before evaluating views or creating the store.
Read and write errors propagate without retrying another backend.
Both native writers share the same block boundaries, index format and
session cache.

With the native backend, set \code{options(rdstore.reuse = TRUE)} before
the first save to cache array blocks in this session (default off).
Eligibility depends on the underlying storage type. Logical, integer,
double, complex, raw and character vectors and arrays need at least 1 MiB of values
each, excluding attributes. This includes factor codes, dates and classed
arrays. The cache follows list and expression elements, S4 slots and
nonstructural attributes up to 32 levels deep, in serialization order.
Names, dimensions, dimension names, classes, row names, time-series
parameters and comments are always serialized normally. Environments,
functions, pairlists and ALTREP objects use ordinary
serialization, except for base wrappers serialized as ordinary vectors.

Each occurrence counts toward a 64 MiB payload budget.
Set \code{options(rdstore.reuse_mib = 256L)} to raise the limit
(integer range 1 to 256 MiB). Vectors exceeding the remaining budget
are serialized normally, including their attributes. Preparing nested
attributes can require a temporary copy of the containing atomic vector.

For character vectors the minimum counts 8 bytes per element plus the
original string bytes. The budget also counts one reference per element.
The cache holds private copies of the references to immutable strings
and can keep them alive after the input is removed. It compares groups of
4,096 elements, including encoding marks and missing values. Unchanged
groups reuse their serialized records. Length changes can shift subsequent
block boundaries and require new hashes and writes.

For fixed-width types the first save copies data into private blocks. Later saves
compare the current bytes with those copies before reusing a block, even
after in-place changes. The entire array is scanned. Fragments sharing a
block with metadata are encoded again. Logical, integer and raw blocks are
re-encoded when their starting offset changes. Views are always recomputed.
A full replacement can require space for both old and new copies.
Only a successful save replaces the cache. A successful save with reuse
disabled or the R backend clears it. Reuse does not change the store format
or read-time verification.
}
\value{Saving invisibly returns new block count, bytes added including the index, and uncompressed bytes reused. Reading returns the object or view. Information lists compressed block bytes per stream excluding the index.}
\examples{
path <- tempfile()
fit <- lm(mpg ~ wt, mtcars)
rd_save(fit, path, "first", list(beta = coef))
rd_read(path, "first", "beta")
rd_info(path, "first")
unlink(path, recursive = TRUE)
}
