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
\value{Saving invisibly returns new block count, bytes added including the index, and uncompressed bytes reused. Reading returns the object or view. Information lists compressed block bytes per stream excluding the index.}
\examples{
path <- tempfile()
fit <- lm(mpg ~ wt, mtcars)
rd_save(fit, path, "first", list(beta = coef))
rd_read(path, "first", "beta")
rd_info(path, "first")
unlink(path, recursive = TRUE)
}
