library(rdstore)

# Exercise both sides of the small-stream probe, repeated metadata, a final
# singleton, and transitions to large frames in either half of a request.
test_scheduling <- function() {
  old <- options(rdstore.threads = 0L, rdstore.reuse = FALSE, rdstore.reader = "auto")
  readers <- "auto"
  if (.Call(getFromNamespace("rust_available", "rdstore"))) readers <- c("auto", "c")
  root <- tempfile()
  on.exit({
    options(old)
    unlink(root, recursive = TRUE)
  })
  original <- file.path(root, "original")
  candidate <- file.path(root, "candidate")
  read_index <- function(path, id) {
    readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
  }
  x <- lapply(seq_len(49), function(i) rep(as.double(i), 5000L))
  set.seed(42)
  cases <- list(
    many = x,
    repeated = rep(x[1], 49),
    tails = lapply(seq_along(x), function(i) list(i, x[[i]])),
    compressible = replace(x, 24L, list(rep(0, 2^17))),
    incompressible = replace(x, 25L, list(rnorm(2^17))),
    early = c(list(rep(1, 2^18)), x),
    short = x[1:31],
    threshold = x[1:32]
  )
  views <- list(first = function(z) z[[1]])
  total <- 0
  for (id in names(cases)) {
    value <- cases[[id]]
    options(rdstore.threads = 0L)
    ref <- rd_save(value, original, id, views)
    ids <- read_index(original, id)
    for (n in c(1L, 2L, 4L, 8L)) {
      for (reader in readers) {
        options(rdstore.threads = n, rdstore.reader = reader)
        stopifnot(identical(rd_read(original, id), value))
      }
    }
    options(rdstore.threads = 4L, rdstore.reader = "auto")
    result <- rd_save(value, candidate, id, views)
    again <- rd_save(value, candidate, paste0(id, "-again"), views)
    total <- total + result$added_bytes + again$added_bytes
    stopifnot(
      identical(read_index(candidate, id), ids),
      identical(result$new_blocks, ref$new_blocks),
      identical(result$reused_raw_bytes, ref$reused_raw_bytes),
      again$new_blocks == 0
    )
    options(rdstore.threads = 0L)
    stopifnot(
      identical(rd_read(candidate, id), value),
      identical(rd_read(candidate, id, "first"), value[[1]])
    )
  }

  files <- list.files(candidate, recursive = TRUE, full.names = TRUE)
  stopifnot(total == sum(file.size(files)))

  # A valid Zstandard frame under the wrong ID must fail verification even
  # when its partner succeeds. The independent view must still be readable.
  options(rdstore.threads = 4L)
  ids <- read_index(candidate, "many")$full
  stopifnot(length(ids) >= 64L)
  bad <- ids[[12]]
  writeBin(memCompress(as.raw(1L), "zstd"), file.path(candidate, "blocks", bad))
  for (reader in readers) {
    options(rdstore.reader = reader)
    err <- tryCatch(rd_read(candidate, "many"), error = conditionMessage)
    stopifnot(
      identical(err, paste("Corrupt block", bad)),
      identical(rd_read(candidate, "many", "first"), x[[1]])
    )
  }
  options(rdstore.reader = "auto")

  # Block the second destination of a write request. No index may be
  # published on failure. A fresh save can reuse already published blocks.
  if (getFromNamespace("codec_threads", "rdstore")() > 0L) {
    failed <- file.path(root, "failed")
    blocked <- read_index(original, "tails")$full[[6]]
    obstacle <- file.path(failed, "blocks", blocked)
    dir.create(obstacle, recursive = TRUE)
    err <- tryCatch(rd_save(cases$tails, failed, "attempt"), error = conditionMessage)
    stopifnot(
      identical(err, paste("Invalid block file", blocked)),
      !file.exists(file.path(failed, "snapshots", "attempt.rds")),
      !length(list.files(file.path(failed, "blocks"), "^\\.rdstore-", all.files = TRUE))
    )
    unlink(obstacle, recursive = TRUE)
    rd_save(cases$tails, failed, "attempt")
    stopifnot(identical(rd_read(failed, "attempt"), cases$tails))
  }
}

test_scheduling()
