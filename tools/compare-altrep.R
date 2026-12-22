library(rdstore)

# Developer experiment only. Build a separate library from this checkout
# with RDSTORE_EXPERIMENTAL_ALTREP=1. Tracking copies the original matrix.
# That setup cost and cache preparation are outside the timed interval.
# Rscript --vanilla tools/compare-altrep.R [matrix MiB] [rounds]
compare_altrep <- function(fit, args = commandArgs(trailingOnly = TRUE)) {
  mib <- if (length(args)) as.integer(args[[1]]) else 64L
  rounds <- if (length(args) > 1) as.integer(args[[2]]) else 15L
  stopifnot(mib >= 1L, mib <= 256L, rounds > 0L)
  if (!exists("rd_array", asNamespace("rdstore"), inherits = FALSE)) {
    stop("This benchmark requires a private ALTREP build")
  }
  wrap <- getFromNamespace("rd_array", "rdstore")
  replace_one <- getFromNamespace("rd_replace", "rdstore")

  track <- getFromNamespace("track_matrix", "rdstore")
  methods <- c("ordinary", "ALTREP", "explicit index", "S3 linear", "S3 row/col")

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
  alt <- fit
  alt$draws <- .Call(wrap, fit$draws)

  tracked <- fit
  tracked$draws <- track(fit$draws)

  time_assignment <- function(i, mode) {
    id <- paste0("update", mode, "-", i)
    rd_save(fit, path, paste0(id, "-seed"), views)
    x <- if (mode == 1L) fit else if (mode <= 3L) alt else tracked
    at <- as.integer(1 + floor((i - 1) * (length(x$draws) - 1) / max(1, rounds - 1)))
    value <- as.double(i + mode * rounds)
    row <- (at - 1L) %% nrow(x$draws) + 1L
    col <- (at - 1L) %/% nrow(x$draws) + 1L
    gc()
    start <- as.numeric(Sys.time())
    if (mode == 3L) {
      x$draws <- .Call(replace_one, x$draws, at, value)
    } else if (mode == 5L) {
      x$draws[row, col] <- value
    } else {
      x$draws[at] <- value
    }
    edited <- as.numeric(Sys.time())
    stats <- rd_save(x, path, id, views)
    saved <- as.numeric(Sys.time())
    stopifnot(stats$new_blocks == 1, x$draws[at] == value,
              alt$draws[at] == fit$draws[at], fit$draws[at] != value)
    if (mode >= 4L) {
      stopifnot(inherits(x$draws, "rdstore_matrix"),
                tracked$draws[at] == fit$draws[at])
    }
    if (i == rounds) {
      expected <- fit
      expected$draws[at] <- value
      stopifnot(identical(rd_read(path, id), expected))
    }
    data.frame(method = methods[mode],
               edit_ms = 1000 * (edited - start), save_ms = 1000 * (saved - edited),
               total_ms = 1000 * (saved - start))
  }

  samples <- lapply(seq_len(rounds), function(i) {
    order <- 1L + ((i + seq_along(methods)) %% length(methods))
    do.call(rbind, lapply(order, function(mode) time_assignment(i, mode)))
  })
  cat(mib, "MiB, median over", rounds, "rounds\n")
  print(aggregate(. ~ method, do.call(rbind, samples), median), row.names = FALSE)
}

compare_altrep(lm(mpg ~ wt + cyl, data = mtcars))
