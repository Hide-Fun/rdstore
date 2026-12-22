library(rdstore)

# Rscript --vanilla inst/compare-reuse.R [matrix MiB] [pairs]
compare_reuse <- function(fit, args = commandArgs(trailingOnly = TRUE)) {
  mib <- if (length(args)) as.integer(args[[1]]) else 16L
  pairs <- if (length(args) > 1L) as.integer(args[[2]]) else 15L
  stopifnot(mib >= 1L, mib <= 64L, pairs > 0L)

  save_ms <- function(expr) {
    start <- as.numeric(Sys.time())
    force(expr)
    (as.numeric(Sys.time()) - start) * 1000
  }

  store <- tempfile()
  old <- options(rdstore.reuse = TRUE, rdstore.reuse_mib = 64L)
  on.exit({
    options(old)
    unlink(store, recursive = TRUE)
  })
  stopifnot(getFromNamespace("codec_threads", "rdstore")() > 0L)
  set.seed(42)
  fit$draws <- matrix(rnorm(mib * 2^17), ncol = 8)
  views <- list(beta = coef, vcov = vcov)
  rd_save(fit, store, "initial", views)

  # Alternate order. Every change creates a fresh coefficient block.
  time_coefficient <- function(i, reuse) {
    prefix <- paste0("r", i, "-", reuse)
    same <- paste0(prefix, "-same")
    changed <- paste0(prefix, "-changed")
    options(rdstore.reuse = TRUE)
    rd_save(fit, store, prefix, views)
    options(rdstore.reuse = reuse)
    unchanged_ms <- save_ms(a <- rd_save(fit, store, same, views))
    fit$coefficients[1] <- fit$coefficients[1] + 2 * i + as.integer(reuse)
    coefficient_ms <- save_ms(b <- rd_save(fit, store, changed, views))
    stopifnot(
      a$new_blocks == 0,
      b$new_blocks == 2,
      identical(rd_read(store, changed, "beta"), coef(fit))
    )
    if (i == pairs) stopifnot(identical(rd_read(store, changed), fit))
    data.frame(reuse, unchanged_ms, coefficient_ms)
  }

  samples <- lapply(seq_len(pairs), function(i) {
    first <- i %% 2 == 0
    rbind(time_coefficient(i, first), time_coefficient(i, !first))
  })
  results <- do.call(rbind, samples)
  cat(mib, "MiB, median over", pairs, "pairs\n")
  print(aggregate(. ~ reuse, data = results, FUN = median), row.names = FALSE)
}

# Create the model outside the benchmark so its formula uses the global environment.
compare_reuse(lm(mpg ~ wt + cyl, data = mtcars))
