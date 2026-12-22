library(rdstore)

# Rscript --vanilla inst/compare-blocks.R [matrix MiB] [pairs]
compare_blocks <- function(fit, args = commandArgs(trailingOnly = TRUE)) {
  mib <- if (length(args)) as.integer(args[[1]]) else 64L
  pairs <- if (length(args) >= 2L) as.integer(args[[2]]) else 15L
  stopifnot(mib >= 1L, mib <= 256L, pairs >= 1L)

  path <- tempfile()
  old <- options(rdstore.reuse = TRUE, rdstore.reuse_mib = max(64L, mib))
  on.exit({
    options(old)
    unlink(path, recursive = TRUE)
  })
  stopifnot(getFromNamespace("codec_threads", "rdstore")() > 0L)
  set.seed(42)
  fit$draws <- matrix(rnorm(mib * 2^17), ncol = 8)
  views <- list(beta = coef, vcov = vcov)
  rd_save(fit, path, "initial", views)
  cache <- getFromNamespace("session_cache", "rdstore")
  stopifnot(length(cache$entry) == 1L)

  time_edit <- function(i, reuse) {
    id <- paste0("update", i, "-", reuse)
    # Both modes start from the same matrix and perform copy-on-modify.
    options(rdstore.reuse = TRUE)
    rd_save(fit, path, paste0(id, "-seed"), views)
    options(rdstore.reuse = reuse)
    same_id <- paste0(id, "-same")
    gc()
    start <- as.numeric(Sys.time())
    same <- rd_save(fit, path, same_id, views)
    unchanged_ms <- 1000 * (as.numeric(Sys.time()) - start)
    stopifnot(same$new_blocks == 0)

    x <- fit
    at <- 1 + floor((i - 1) * (length(x$draws) - 1) / max(1, pairs - 1))
    value <- i + 100 + as.integer(reuse) * pairs
    gc()
    start <- as.numeric(Sys.time())
    x$draws[at] <- value
    edited <- as.numeric(Sys.time())
    stats <- rd_save(x, path, id, views)
    saved <- as.numeric(Sys.time())
    stopifnot(stats$new_blocks == 1)
    if (i == pairs) stopifnot(identical(x, rd_read(path, id)))
    data.frame(
      reuse, unchanged_ms,
      edit_ms = 1000 * (edited - start),
      save_ms = 1000 * (saved - edited),
      total_ms = 1000 * (saved - start)
    )
  }

  samples <- lapply(seq_len(pairs), function(i) {
    first <- i %% 2 == 0
    rbind(time_edit(i, first), time_edit(i, !first))
  })
  cat(mib, "MiB, median over", pairs, "pairs\n")
  print(aggregate(. ~ reuse, do.call(rbind, samples), median), row.names = FALSE)
}

compare_blocks(lm(mpg ~ wt + cyl, data = mtcars))
