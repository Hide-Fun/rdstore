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
