library(rdstore)
s <- tempfile()
set.seed(42)
fit <- lm(mpg ~ wt + cyl, data = mtcars)
fit$draws <- matrix(rnorm(2^21), ncol = 8)
v <- list(beta = coef, vcov = vcov)
a <- rd_save(fit, s, "a", v)
print(a)
print(rd_info(s, "a"))
stopifnot(identical(rd_read(s, "a", "beta"), coef(fit)),
          identical(rd_read(s, "a", "vcov"), vcov(fit)),
          identical(rd_read(s, "a"), fit))
fit$draws[500000] <- 1
b <- rd_save(fit, s, "b", v)
print(b)
stopifnot(b$added_bytes < a$added_bytes / 8,
          identical(rd_read(s, "b"), fit),
          rd_read(s, "a")$draws[500000] != 1,
          inherits(try(rd_save(fit, s, "a"), silent = TRUE), "try-error"))
e <- new.env(parent = emptyenv())
e$self <- e
rd_save(list(e, e, NULL, factor("菌")), s, "env")
y <- rd_read(s, "env")
stopifnot(identical(y[[1]], y[[2]]), identical(y[[1]], y[[1]]$self),
          identical(y[[4]], factor("菌")))
idx <- readRDS(file.path(s, "snapshots", "a.rds"))
unlink(file.path(s, "blocks", idx$full[2]))
stopifnot(identical(rd_read(s, "a", "beta"), coef(fit)),
          inherits(try(rd_read(s, "a"), silent = TRUE), "try-error"))
unlink(s, recursive = TRUE)
local({
    path <- tempfile()
    m <- lm(mpg ~ wt, mtcars)
    rd_save(m, path, "local")
    restored <- rd_read(path, "local")
    stopifnot(identical(predict(m), predict(restored)),
              identical(environment(terms(restored)), environment(terms(restored$model))))
    unlink(path, recursive = TRUE)
})

# Alternating metadata and vector runs, including a changed tail and full blocks.
local({
  path <- tempfile()
  x <- rep(list(rep(0, 5000)), 80)
  x[[40]][5000] <- 1
  x$large <- rep(0, 3 * 2^17)
  x$large[2^17 + 1] <- 1
  first <- rd_save(x, path, "first")
  second <- rd_save(x, path, "second")
  size <- length(serialize(x, NULL, version = 3))
  stopifnot(
    first$reused_raw_bytes > 0,
    second$new_blocks == 0,
    second$reused_raw_bytes == size,
    identical(rd_read(path, "first"), x),
    identical(rd_read(path, "second"), x)
  )

  # A previous read must never mask corruption of a shared block.
  ids <- readRDS(file.path(path, "snapshots", "first.rds"))$full
  shared <- ids[duplicated(ids)][1]
  writeBin(memCompress(as.raw(0), "zstd"), file.path(path, "blocks", shared))
  err <- tryCatch(rd_read(path, "first"), error = conditionMessage)
  stopifnot(identical(err, paste0("Corrupt block ", shared)))
  unlink(path, recursive = TRUE)
})

# The v1 index, block keys and byte counts are shared across codecs.
local({
  old <- options(rdstore.threads = 0L)
  on.exit(options(old))
  path <- tempfile("rdstore-菌-")
  on.exit(unlink(path, recursive = TRUE), add = TRUE)
  x <- list(
    raw(32767), raw(32768), raw(32769), raw(1048577),
    rep(list(rep(0.5, 5000)), 90),
    rep(c(1.25, NA_real_, -Inf), 2^17)
  )
  x[[5]][[70]][5000] <- -1
  views <- list(n = length, first = function(x) x[[1]])
  legacy <- rd_save(x, path, "legacy", views)
  legacy_idx <- readRDS(file.path(path, "snapshots", "legacy.rds"))
  stopifnot(length(legacy_idx$full) > 64L)
  for (n in c(1L, 2L, 4L, 8L)) {
    options(rdstore.threads = n)
    id <- paste0("native", n)
    stopifnot(
      identical(rd_read(path, "legacy"), x),
      identical(rd_read(path, "legacy", "first"), x[[1]])
    )
    result <- rd_save(x, path, id, views)
    idx <- readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
    stopifnot(identical(idx, legacy_idx), result$new_blocks == 0)
  }
  other <- file.path(path, "new")
  native <- rd_save(x, other, "first", views)
  options(rdstore.threads = 0L)
  stopifnot(
    identical(rd_read(other, "first"), x),
    identical(rd_read(other, "first", "n"), length(x)),
    identical(native$new_blocks, legacy$new_blocks),
    identical(native$reused_raw_bytes, legacy$reused_raw_bytes)
  )
})

# Reject incomplete or excessive data, even if individual keys match.
local({
  path <- tempfile()
  on.exit(unlink(path, recursive = TRUE))
  rd_save(NULL, path, "empty")
  idx <- readRDS(file.path(path, "snapshots", "empty.rds"))
  expect_failure <- function(ids) {
    idx$full <- ids
    writeBin(serialize(idx, NULL), file.path(path, "snapshots", "invalid.rds"))
    stopifnot(inherits(try(rd_read(path, "invalid"), silent = TRUE), "try-error"))
  }
  expect_failure(rep(idx$full, 4))
  for (bytes in list(c(serialize(NULL, NULL), as.raw(0)), raw(2^20 + 1L))) {
    id <- digest::digest(bytes, algo = "blake3", serialize = FALSE)
    writeBin(memCompress(bytes, "zstd"), file.path(path, "blocks", id))
    expect_failure(id)
  }
  stopifnot(is.null(rd_read(path, "empty")))
})
