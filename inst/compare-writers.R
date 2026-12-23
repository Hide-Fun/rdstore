library(rdstore)

# Rscript --vanilla inst/compare-writers.R [workers] [resave-pairs]
# The optional second argument repeats only the two largest numeric resaves.
# Use the same size grid, random seed and inputs as the read comparison.
source(system.file("compare-readers.R", package = "rdstore", mustWork = TRUE), local = TRUE)

writer_cases <- function() {
  cases <- reader_cases()
  # Limit fresh writes of large payloads. Use an even number of pairs so
  # each writer goes first equally often, even for the largest input.
  band <- findInterval(cases$kib, c(128, 512, 2048, 16384, 65536))
  cases$pairs <- c(32L, 20L, 12L, 8L, 6L, 4L)[band + 1L]
  cases
}

writer_inputs <- function(kind, kib, x = reader_input(kind, kib), trial = 1L) {
  force(x)
  edit <- function(value) {
    if (is.data.frame(x)) {
      x[ceiling(nrow(x) / 2), 1L] <- -value
    } else {
      x[ceiling(length(x) / 2)] <- switch(kind,
        text = sprintf("t%07d", value),
        double = -as.double(value),
        -value
      )
    }
    x
  }
  inputs <- list(first = x, same = x, edit = edit(2L * trial - 1L))
  if (kib >= 1024L) {
    # Prime from x in the same store. A different replacement at the same
    # position makes the second edit new without rewriting the entire input.
    inputs <- c(inputs, list(prime = x, warm_same = x, warm_edit = edit(2L * trial)))
  }
  inputs
}

time_writer <- function(writer, inputs, collect, store = NULL, trial = 1L) {
  options(rdstore.writer = writer, rdstore.reuse = FALSE)
  times <- numeric()
  stats <- indexes <- list()
  saved_index <- function(name) {
    index <- file.path(store, "snapshots", paste0(name, ".rds"))
    readBin(index, "raw", file.size(index))
  }
  prefix <- ""
  if (is.null(store)) {
    store <- tempfile()
    on.exit(unlink(store, recursive = TRUE, expand = FALSE))
  } else {
    inputs$first <- NULL
    indexes$first <- saved_index("first")
    prefix <- paste0(trial, "-")
  }
  for (id in names(inputs)) {
    if (id == "prime") options(rdstore.reuse = TRUE)
    x <- inputs[[id]]
    name <- paste0(prefix, id)
    if (collect) gc()
    start <- as.numeric(Sys.time())
    result <- rd_save(x, store, name)
    end <- as.numeric(Sys.time())
    if (id != "prime") times[id] <- 1000 * (end - start)
    stats[[id]] <- result
    if (id == "prime") {
      stopifnot(length(getFromNamespace("session_cache", "rdstore")$entry) == 1L)
    }
  }
  # Check after all writes so that reads cannot warm a store between saves.
  for (id in names(inputs)) {
    name <- paste0(prefix, id)
    indexes[[id]] <- saved_index(name)
    changed <- id %in% c("first", "edit", "warm_edit")
    if ((stats[[id]]$new_blocks > 0) != changed ||
        (!changed && !identical(indexes[[id]], indexes$first)) ||
        !identical(inputs[[id]], rd_read(store, name), num.eq = FALSE, single.NA = FALSE)) {
      stop("Unexpected save or restoration for ", writer, " at ", id)
    }
  }
  list(times = times, stats = stats, indexes = indexes)
}

writer_pair <- function(inputs, i, collect, stores = NULL) {
  writers <- c("c", "rust")
  results <- list()
  for (writer in if (i %% 2L == 1L) writers else rev(writers)) {
    results[[writer]] <- time_writer(writer, inputs, collect, stores[[writer]], i)
  }
  stopifnot(
    identical(results$c$stats, results$rust$stats),
    identical(results$c$indexes, results$rust$indexes)
  )
  cbind(c = results$c$times, rust = results$rust$times)
}

# Share only immutable seed files. Both writers must still create a new
# block for each edit in their own directories, regardless of trial order.
seed_writers <- function(x, root) {
  stores <- list(c = file.path(root, "a"), rust = file.path(root, "b"))
  options(rdstore.writer = "c", rdstore.reuse = FALSE)
  rd_save(x, stores$c, "first")
  for (dir in c("blocks", "snapshots")) {
    stopifnot(dir.create(file.path(stores$rust, dir), recursive = TRUE))
  }
  files <- list.files(stores$c, recursive = TRUE, all.files = TRUE)
  stopifnot(
    all(file.link(file.path(stores$c, files), file.path(stores$rust, files))),
    identical(rd_read(stores$rust, "first"), x)
  )
  stores
}

compare_writers <- function(workers = 4L, resave_pairs = NULL) {
  old <- options(
    rdstore.threads = workers, rdstore.chunking = "auto", rdstore.reuse = FALSE,
    rdstore.reuse_mib = 64L, rdstore.reader = "auto", rdstore.writer = "auto"
  )
  on.exit(options(old))
  if (!.Call(getFromNamespace("rust_available", "rdstore")) ||
      getFromNamespace("codec_threads", "rdstore")() == 0L) {
    stop("Install with --configure-args=--enable-rust and use 1 to 8 workers")
  }
  cases <- writer_cases()
  if (!is.null(resave_pairs)) {
    stopifnot(
      length(resave_pairs) == 1L, is.finite(resave_pairs), resave_pairs >= 2L,
      resave_pairs %% 2L == 0L, resave_pairs <= .Machine$integer.max %/% 2L
    )
    cases <- data.frame(
      kind = c("double", "integer"), kib = c(65536L, 16384L),
      pairs = as.integer(resave_pairs)
    )
  }
  cat(R.version.string, "on", R.version$platform, "with", workers, "worker(s)\n")
  # Warm single-block, parallel and cache paths before collecting samples.
  writer_pair(writer_inputs("scalar", 0), 1L, FALSE)
  writer_pair(writer_inputs("integer", 1024L), 2L, TRUE)
  extra <- if (!is.null(resave_pairs)) "  Rust faster  Paired time change (Q1 to Q3)" else ""
  cat("Input      KiB  Pairs Operation    C (ms) Rust (ms) C/Rust", extra, "\n", sep = "")
  bench_case <- function(i) {
    spec <- cases[i, ]
    x <- reader_input(spec$kind, spec$kib)
    stores <- NULL
    if (is.null(resave_pairs)) {
      inputs <- writer_inputs(spec$kind, spec$kib, x)
    } else {
      root <- tempfile()
      on.exit(unlink(root, recursive = TRUE, expand = FALSE))
      stores <- seed_writers(x, root)
    }
    gc()
    times <- lapply(seq_len(spec$pairs), function(j) {
      if (!is.null(stores)) inputs <- writer_inputs(spec$kind, spec$kib, x, j)
      writer_pair(inputs, j, spec$kib >= 512L, stores)
    })
    values <- simplify2array(times)
    med <- apply(values, c(1L, 2L), median)
    detail <- ""
    if (!is.null(resave_pairs)) {
      change <- 100 * (values[, "rust", ] / values[, "c", ] - 1)
      bounds <- apply(change, 1L, quantile, probs = c(0.25, 0.75))
      detail <- sprintf(
        "      %d/%d     %+.1f%% to %+.1f%%",
        rowSums(change < 0), spec$pairs, bounds[1L, ], bounds[2L, ]
      )
    }
    cat(sprintf(
      "%-7s %6s %5d %-10s %8.3f %8.3f %6.3f%s\n",
      spec$kind, if (spec$kib == 0) "-" else spec$kib, spec$pairs,
      rownames(med), med[, 1L], med[, 2L], med[, 1L] / med[, 2L], detail
    ), sep = "")
    values
  }
  invisible(lapply(seq_len(nrow(cases)), bench_case))
}

if (sys.nframe() == 0L) {
  writer_args <- commandArgs(trailingOnly = TRUE)
  compare_writers(
    if (length(writer_args)) as.numeric(writer_args[[1]]) else 4L,
    if (length(writer_args) > 1L) as.numeric(writer_args[[2]])
  )
}
