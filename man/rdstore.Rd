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
Both backends use the same version 1 store. On POSIX systems, installation
enables native block processing if \code{pkg-config} finds \code{libzstd}
1.4 or later and the compiler can link it. Otherwise the package uses \pkg{digest} and R's built-in
Zstandard functions.

Set \code{options(rdstore.threads = n)} to select block processing.
Use 0 for the R backend, 1 for native processing on the calling thread,
or 2 through 8 to limit the number of background workers per operation
(default 4). Each worker needs its own buffers. Only the calling thread
accesses R objects. Workers may complete out of order, but stored blocks
are indexed in serialization order. Each read verifies blocks before use.

With the native backend, set \code{options(rdstore.reuse = TRUE)} before
the first save to cache array blocks in this session (default off).
Eligible objects are ordinary unclassed integer or double vectors and arrays
of at least 1 MiB with no attributes except plain dimensions and dimension
names. The cache follows list elements and selected S4 slots up to 32
levels deep. Each occurrence counts toward a 64 MiB
payload budget in traversal order. Set \code{options(rdstore.reuse_mib = 256L)}
to raise the limit (integer range 1 to 256 MiB).

For \pkg{Matrix} objects of class \code{dgCMatrix}, \code{dgRMatrix} or
\code{dgTMatrix}, each index, pointer and value vector is considered
separately. For \code{SummarizedExperiment} and \code{RangedSummarizedExperiment}
objects, reuse applies to eligible assays stored in \code{SimpleAssays}
backed by a \pkg{S4Vectors} \code{SimpleList}. Other S4 objects, labels
and metadata use ordinary serialization.

The first save copies eligible data into private blocks. Later saves
compare the current bytes with those copies before reusing a block, even
after in-place changes. The entire array is scanned. Fragments sharing a
block with metadata are encoded again. Integer blocks are re-encoded when
their starting offset changes. Views are always recomputed.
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
