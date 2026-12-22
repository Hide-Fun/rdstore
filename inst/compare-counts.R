library(rdstore)

# Rscript --vanilla inst/compare-counts.R [rounds] [both|on|off|rds]
# Use the same script with either installed version. Edit time is excluded.
compare_counts <- function(args = commandArgs(trailingOnly = TRUE)) {
  rounds <- if (length(args)) as.integer(args[[1]]) else 3L
  mode <- if (length(args) > 1L) args[[2]] else "both"
  stopifnot(rounds >= 1L, mode %in% c("both", "on", "off", "rds"))
  modes <- if (mode == "both") c("off", "on") else mode
  for (package in c("Matrix", "S4Vectors", "SummarizedExperiment")) {
    if (!requireNamespace(package, quietly = TRUE)) stop("Missing package ", package)
  }
  old <- options(rdstore.threads = 4L, rdstore.reuse_mib = 64L, rdstore.reuse = FALSE)
  scratch <- tempfile()
  on.exit({
    options(old)
    unlink(scratch, recursive = TRUE)
  })
  if (mode != "rds" && getFromNamespace("codec_threads", "rdstore")() == 0L) {
    stop("Array reuse requires the native backend")
  }
  set.seed(42)
  dense <- matrix(
    rnbinom(16000L * 256L, size = 2, mu = 10), 16000L,
    dimnames = list(paste0("G", 1:16000), paste0("S", 1:256))
  )
  storage.mode(dense) <- "integer"
  sparse <- Matrix::rsparsematrix(
    16000L, 4096L, density = 0.02, rand.x = function(n) rpois(n, 2) + 1
  )
  dimnames(sparse) <- list(rownames(dense), paste0("C", 1:4096))
  experiment <- SummarizedExperiment::SummarizedExperiment(
    assays = list(counts = sparse),
    colData = S4Vectors::DataFrame(batch = rep(1:2, 2048L))
  )
  original <- list(dense = dense, sparse = sparse, experiment = experiment)
  dense[15000, 80] <- 77L
  sparse@x[100000] <- 77
  SummarizedExperiment::colData(experiment)$batch[1] <- 77L
  changed <- list(dense = dense, sparse = sparse, experiment = experiment)
  cache <- getFromNamespace("session_cache", "rdstore")
  rd_save(NULL, scratch, "warm")
  stopifnot(is.null(rd_read(scratch, "warm")))

  counts_trial <- function(kind, setting, i) {
    x <- original[[kind]]
    y <- changed[[kind]]
    path <- tempfile()
    on.exit(unlink(path, recursive = TRUE))
    files <- file.path(path, c("a", "b", "c"))
    options(rdstore.reuse = FALSE)
    rd_save(NULL, scratch, paste(kind, setting, i, sep = "-"))
    options(rdstore.reuse = setting == "on")
    clock_ms <- function() 1000 * as.numeric(Sys.time())
    if (setting == "rds") {
      dir.create(path)
      gc()
      a <- clock_ms()
      saveRDS(x, files[1], compress = "zstd")
      b <- clock_ms()
      restored <- readRDS(files[1])
      c <- clock_ms()
      saveRDS(x, files[2], compress = "zstd")
      d <- clock_ms()
      saveRDS(y, files[3], compress = "zstd")
      e <- clock_ms()
      bytes <- sum(file.size(files))
      added <- file.size(files[3])
      stopifnot(identical(y, readRDS(files[3])))
    } else {
      gc()
      a <- clock_ms()
      first <- rd_save(x, path, "a")
      b <- clock_ms()
      restored <- rd_read(path, "a")
      c <- clock_ms()
      same <- rd_save(x, path, "b")
      d <- clock_ms()
      edit <- rd_save(y, path, "c")
      e <- clock_ms()
      bytes <- sum(file.size(list.files(path, recursive = TRUE, full.names = TRUE)))
      added <- edit$added_bytes
      stopifnot(
        same$new_blocks == 0, edit$new_blocks == 1,
        bytes == first$added_bytes + same$added_bytes + added,
        identical(rd_read(path, "b"), x), identical(rd_read(path, "c"), y)
      )
    }
    stopifnot(identical(restored, x), methods::validObject(restored))
    data.frame(
      kind, setting, first_ms = b - a, read_ms = c - b, same_ms = d - c,
      edit_ms = e - d, bytes, added, cached = length(cache$entry),
      cache_mib = as.numeric(object.size(cache$entry)) / 2^20
    )
  }

  results <- list()
  for (i in seq_len(rounds)) {
    for (j in seq_along(original)) {
      kind <- names(original)[1L + (i + j - 2L) %% length(original)]
      order <- if ((i + j) %% 2L) modes else rev(modes)
      for (setting in order) {
        results[[length(results) + 1L]] <- counts_trial(kind, setting, i)
      }
    }
  }
  cat("Medians over", rounds, "round(s). Bytes include all three snapshots.\n")
  print(aggregate(. ~ kind + setting, do.call(rbind, results), median), row.names = FALSE)
}

compare_counts()
