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
