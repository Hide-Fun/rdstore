library(rdstore)

# Rscript --vanilla inst/compare-nested.R [MiB per array] [pairs] [replace]
compare_nested <- function(fit, args = commandArgs(trailingOnly = TRUE)) {
  mib <- if (length(args)) as.integer(args[[1]]) else 16L
  pairs <- if (length(args) > 1L) as.integer(args[[2]]) else 15L
  replace <- length(args) >= 3L && args[[3]] == "replace"
  stopifnot(mib >= 1L, mib <= 16L, pairs >= 1L)

  path <- tempfile()
  old <- options(rdstore.reuse = TRUE, rdstore.reuse_mib = 64L)
  on.exit({
    options(old)
    unlink(path, recursive = TRUE)
  })
  stopifnot(getFromNamespace("codec_threads", "rdstore")() > 0L)
  set.seed(42)
  draw <- function() matrix(rnorm(mib * 2^17), ncol = 8)
  fit$chains <- list(list(draw(), draw()), list(draw(), draw()))
  views <- list(beta = coef, vcov = vcov)
  rd_save(fit, path, "initial", views)

  time_nested <- function(i, k, reuse) {
    id <- paste("trial", i, k, reuse, sep = "-")
    # Seed the same original contents before each timed save.
    options(rdstore.reuse = TRUE)
    rd_save(fit, path, paste0(id, "-seed"), views)
    x <- fit
    for (j in seq_len(k)) {
      # Give each trial a distinct block so both modes pay for publication.
      if (replace) {
        x$chains[[j]][[j]] <- draw()
      } else {
        x$chains[[j]][[j]][1] <- 100 * i + 10 * k + as.integer(reuse)
      }
    }
    options(rdstore.reuse = reuse)
    start <- as.numeric(Sys.time())
    result <- rd_save(x, path, id, views)
    ms <- 1000 * (as.numeric(Sys.time()) - start)
    if (replace) {
      stopifnot(result$new_blocks >= mib)
    } else {
      stopifnot(result$new_blocks == k)
    }
    if (i == pairs) stopifnot(identical(rd_read(path, id), x))
    data.frame(changed = k, reuse, ms)
  }

  samples <- lapply(seq_len(pairs), function(i) {
    first <- i %% 2 == 0
    do.call(rbind, lapply(if (replace) 1L else 0:2, function(k) {
      rbind(time_nested(i, k, first), time_nested(i, k, !first))
    }))
  })
  if (replace) cat("Replacing one full array per trial.\n")
  cat("4 arrays of", mib, "MiB each, median of", pairs, "pairs\n")
  print(aggregate(ms ~ changed + reuse, do.call(rbind, samples), median),
        row.names = FALSE)
}

compare_nested(lm(mpg ~ wt + cyl, data = mtcars))
