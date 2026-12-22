library(rdstore)

# A fresh v1 index from the R backend is the reference for each case.
test_counts <- function() {
  old <- options(rdstore.reuse = TRUE, rdstore.reuse_mib = 64L, rdstore.threads = 4L)
  path <- tempfile()
  on.exit({
    options(old)
    unlink(path, recursive = TRUE)
  })
  cache <- getFromNamespace("session_cache", "rdstore")
  native <- getFromNamespace("codec_threads", "rdstore")() > 0L
  index_for <- function(id) readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
  check_counts <- function(id, x, y, entries, workers = 4L, views = list()) {
    options(rdstore.reuse = TRUE, rdstore.threads = workers)
    before <- serialize(x, NULL, version = 3)
    rd_save(x, path, id, views)
    if (native) stopifnot(length(cache$entry) == entries)
    hit <- paste0(id, "-same")
    change <- paste0(id, "-change")
    ref <- paste0(id, "-ref")
    stopifnot(rd_save(x, path, hit, views)$new_blocks == 0)
    rd_save(y, path, change, views)
    restored <- rd_read(path, change)
    stopifnot(
      identical(before, serialize(x, NULL, version = 3)),
      identical(index_for(id), index_for(hit)),
      identical(rd_read(path, id), x),
      identical(restored, y)
    )
    if (isS4(y)) stopifnot(methods::validObject(restored), methods::validObject(x))
    for (name in names(views)) {
      stopifnot(identical(rd_read(path, change, name), views[[name]](y)))
    }
    options(rdstore.threads = 0L)
    check <- rd_save(y, path, ref, views)
    stopifnot(
      is.null(cache$entry), check$new_blocks == 0,
      identical(index_for(change), index_for(ref)),
      identical(rd_read(path, change), y)
    )
  }

  # Integer XDR writes share 32 KiB metadata blocks. Vary both the byte
  # within the split integer and the location of the vector header.
  values <- rep(c(0L, NA_integer_, .Machine$integer.max, -.Machine$integer.max), 2^16)
  for (i in 0:7) {
    x <- list(raw(32716 + i), c(values, rep(1L, i)), raw(13))
    y <- x
    y[[2]][c(1:8, 8184:8200, 16380:16388, length(y[[2]]))] <- 123456789L
    check_counts(paste0("edge", i), x, y, 1L, c(1L, 2L, 4L, 8L)[1L + i %% 4L])
  }
  # A new prefix shifts every block and can change the number of interior IDs.
  a <- list(raw(5), rep(1L, 2^19 + 9L), rep(2, 2^17))
  b <- a
  b[[1]] <- raw(32712)
  b[[2]][2^18] <- -11L
  check_counts("shift", a, b, 2L)
  check_counts("reverse", b, a, 2L)
  check_counts("type", rep(2, 2^17), values, 1L)

  counts <- matrix(values, 2048L, 128L, dimnames = list(
    gene = paste0("G", 1:2048), sample = paste0("S", 1:128)
  ))
  changed <- counts
  changed[2048, 127] <- 77L
  rownames(changed)[1] <- "longer gene label"
  check_counts("labels", counts, changed, 1L, views = list(row = function(z) z[1, ]))
  check_counts("real", counts * 1.0, changed * 1.0, 1L)
  groups <- factor(rep(1:2, 2^17))
  relabeled <- groups
  levels(relabeled) <- c("control", "treated")
  check_counts("levels", groups, relabeled, 1L)
  check_counts("factor", groups, values, 1L)
  flags <- rep(c(TRUE, FALSE, NA), length.out = 2^18 + 1L)
  bytes <- rep(as.raw(0:255), length.out = 2^20 + 1L)
  for (i in 0:3) {
    x <- list(raw(32716 + i), flags, bytes)
    y <- x
    y[[2]][c(1, 8184:8200, length(flags))] <- FALSE
    y[[3]][c(1, 32752:32784, length(bytes))] <- as.raw(17)
    check_counts(paste0("small", i), x, y, 2L)
  }
  check_counts("moved", list(raw(7), flags, bytes), list(raw(11), flags, bytes), 2L)
  if (requireNamespace("data.table", quietly = TRUE)) {
    table <- data.table::data.table(n = rep(4L, 2^19 + 1L))
    options(rdstore.threads = 4L)
    rd_save(table, path, "old")
    at <- c(1L, 8192L, 130001L, nrow(table))
    data.table::set(table, i = at, j = "n", value = c(1L, NA_integer_, -2L, 3L))
    rd_save(table, path, "updated")
    stopifnot(
      identical(rd_read(path, "updated")$n, table$n),
      all(rd_read(path, "old")$n == 4L)
    )
  }

  if (native) {
    options(rdstore.threads = 8L)
    z <- rep(seq_len(100L), length.out = 3 * 2^18)
    z[1 + 0:95 * 8192] <- 101:196
    rd_save(z, path, "source")
    keys <- cache$entry[[1]][[2]]
    stopifnot(length(keys) >= 64L)
    # Fail in the last validation batch. Rebuild a missing file, reject
    # an invalid destination and verify the next successful write and read.
    block <- file.path(path, "blocks", tail(keys, 1L))
    unlink(block)
    stopifnot(rd_save(z, path, "repair")$new_blocks == 1L)
    unlink(block)
    stopifnot(dir.create(block))
    err <- try(rd_save(z, path, "blocked"), silent = TRUE)
    stopifnot(
      inherits(err, "try-error"),
      !file.exists(file.path(path, "snapshots", "blocked.rds"))
    )
    unlink(block, recursive = TRUE)
    stopifnot(rd_save(z, path, "retry")$new_blocks == 1L)
    stopifnot(identical(rd_read(path, "source"), z))
    writeBin(memCompress(as.raw(1), "zstd"), block)
    err <- tryCatch(rd_read(path, "retry"), error = conditionMessage)
    stopifnot(identical(err, paste("Corrupt block", tail(keys, 1L))))
  }

  if (!requireNamespace("Matrix", quietly = TRUE)) return(invisible(NULL))
  sp <- Matrix::sparseMatrix(
    i = rep(seq_len(1024L), 256L), p = (0:256) * 1024L,
    x = rep(c(1, 2, 5, 11), 2^16), dims = c(2048L, 256L),
    dimnames = list(paste0("G", 1:2048), paste0("C", 1:256))
  )
  edit <- sp
  edit@x[100000] <- 77
  check_counts("sparse", sp, edit, 2L)
  check_counts("rows", methods::as(sp, "RsparseMatrix"),
               methods::as(edit, "RsparseMatrix"), 2L)
  check_counts("triplet", methods::as(sp, "TsparseMatrix"),
               methods::as(edit, "TsparseMatrix"), 3L)
  wide <- methods::new("dgCMatrix", p = integer(262145L), Dim = c(1L, 262144L))
  check_counts("wide", wide, wide, 1L)
  reordered <- sp
  attributes(reordered) <- attributes(sp)[c("x", "i", "p", "Dimnames", "Dim", "factors", "class")]
  check_counts("slots", reordered, sp, 2L)
  inserted <- sp
  inserted[2048, 256] <- 4
  check_counts("insert", sp, inserted, 2L)
  inserted[2048, 256] <- 0
  check_counts("drop", inserted, Matrix::drop0(inserted), 2L)

  if (!requireNamespace("SummarizedExperiment", quietly = TRUE) ||
      !requireNamespace("S4Vectors", quietly = TRUE)) return(invisible(NULL))
  se <- SummarizedExperiment::SummarizedExperiment(
    assays = list(counts = sp),
    colData = S4Vectors::DataFrame(batch = rep(1:2, 128))
  )
  updated <- se
  SummarizedExperiment::colData(updated)$batch[1] <- 77L
  check_counts("metadata", se, updated, 2L, views = list(
    batch = function(z) SummarizedExperiment::colData(z)$batch
  ))
  SummarizedExperiment::colData(updated)$label <- paste0("batch", 1:256)
  check_counts("shifted", se, updated, 2L)
  check_counts("ranges", methods::as(se, "RangedSummarizedExperiment"),
               methods::as(updated, "RangedSummarizedExperiment"), 2L)
  counts <- matrix(rep(values, 2L), nrow(sp), ncol(sp), dimnames = dimnames(sp))
  multi <- SummarizedExperiment::SummarizedExperiment(assays = list(counts, sp))
  check_counts("multi", multi, multi, 3L)
  # The same value slots are eligible outside an assay container.
  other <- S4Vectors::SimpleList(counts = counts)
  check_counts("other", other, other, 1L)
}

test_counts()
