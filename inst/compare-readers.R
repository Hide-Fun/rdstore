library(rdstore)

# Rscript --vanilla inst/compare-readers.R [workers]
reader_cases <- function() {
  sizes <- list(
    scalar = 0, mtcars = 0,
    double = c(
      1, 4, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128,
      192, 256, 512, 1024, 2048, 4096, 16384, 65536
    ),
    integer = c(16, 32, 64, 128, 256, 1024, 4096, 16384),
    text = c(16, 32, 64, 128, 256, 1024, 4096, 16384)
  )
  kib <- unlist(sizes, use.names = FALSE)
  pairs <- c(80L, 40L, 24L, 14L, 10L)[1L + findInterval(kib, c(512, 2048, 16384, 65536))]
  data.frame(kind = rep(names(sizes), lengths(sizes)), kib, pairs)
}

reader_input <- function(kind, kib) {
  set.seed(42)
  switch(kind,
    scalar = 1L,
    mtcars = mtcars,
    double = rnorm(kib * 128L),
    integer = sample.int(10000L, kib * 256L, replace = TRUE),
    # Eight ASCII bytes plus the eight-byte serialized header per ID.
    text = sprintf("s%07d", seq_len(kib * 64L))
  )
}

time_readers <- function(store, x, pairs, collect) {
  readers <- c("c", "rust")
  old <- options(rdstore.reader = "c")
  on.exit(options(old))
  times <- matrix(NA_real_, pairs, 2L, dimnames = list(NULL, readers))
  # Include index lookup, integrity checks and R object restoration.
  # Warm both readers twice and alternate which goes first in each pair.
  gc()
  for (i in seq.int(-1L, pairs)) {
    for (reader in if (i %% 2L == 1L) readers else rev(readers)) {
      options(rdstore.reader = reader)
      if (collect) gc()
      start <- as.numeric(Sys.time())
      restored <- rd_read(store, "sample")
      end <- as.numeric(Sys.time())
      if (!identical(x, restored, num.eq = FALSE, single.NA = FALSE)) {
        stop("Restoration failed for ", reader, " at pair ", i)
      }
      restored <- NULL
      if (i > 0L) times[i, reader] <- (end - start) * 1000
    }
  }
  times
}

compare_readers <- function(workers = 4L) {
  old <- options(
    rdstore.threads = workers, rdstore.chunking = "auto", rdstore.reuse = FALSE
  )
  on.exit(options(old))
  if (!.Call(getFromNamespace("rust_available", "rdstore")) ||
      getFromNamespace("codec_threads", "rdstore")() == 0L) {
    stop("Install with --configure-args=--enable-rust and use 1 to 8 workers")
  }
  cases <- reader_cases()
  cat(R.version.string, "on", R.version$platform, "with", workers, "worker(s)\n")
  cat("Input      KiB  Pairs  C (ms) Rust (ms) C/Rust\n")
  run_case <- function(i) {
    spec <- cases[i, ]
    store <- tempfile()
    on.exit(unlink(store, recursive = TRUE, expand = FALSE))
    x <- reader_input(spec$kind, spec$kib)
    rd_save(x, store, "sample")
    times <- time_readers(store, x, spec$pairs, spec$kib >= 512L)
    med <- apply(times, 2, median)
    size <- if (spec$kib == 0) "-" else as.character(spec$kib)
    cat(sprintf(
      "%-7s %6s %5d %8.3f %8.3f %6.3f\n",
      spec$kind, size, spec$pairs, med[1], med[2], med[1] / med[2]
    ))
    times
  }
  invisible(lapply(seq_len(nrow(cases)), run_case))
}

if (sys.nframe() == 0L) {
  reader_args <- commandArgs(trailingOnly = TRUE)
  compare_readers(if (length(reader_args)) as.numeric(reader_args[[1]]) else 4L)
}
