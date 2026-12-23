library(rdstore)

test_writers <- function() {
  old <- options(
    rdstore.writer = NULL, rdstore.reader = "auto", rdstore.threads = 4L,
    rdstore.chunking = "auto", rdstore.reuse = FALSE
  )
  root <- tempfile("writers-\u83cc-")
  on.exit({
    options(old)
    unlink(root, recursive = TRUE, expand = FALSE)
  })
  backend <- getFromNamespace("writer_backend", "rdstore")
  native <- .Call(getFromNamespace("native_available", "rdstore"))
  has_rust <- .Call(getFromNamespace("rust_available", "rdstore"))
  expected <- if (has_rust) "rust" else if (native) "c" else "r"
  stopifnot(identical(backend(), expected))

  # Reject invalid or unavailable writers before evaluating views or creating files.
  reject_writer <- function(writer, threads) {
    options(rdstore.writer = writer, rdstore.threads = threads)
    side_effect <- FALSE
    view <- function(x) side_effect <<- TRUE
    err <- try(rd_save(1L, root, "bad", list(a = view)), silent = TRUE)
    stopifnot(inherits(err, "try-error"), !side_effect, !file.exists(root))
  }
  for (bad in list(NA_character_, "", "other", c("c", "rust"), 1L)) {
    reject_writer(bad, 4L)
  }
  for (writer in c("c", "rust")) reject_writer(writer, 0L)
  if (!native) reject_writer("c", 4L)
  if (!has_rust) reject_writer("rust", 4L)
  # The default and explicit auto select the same writer even with a
  # different reader, and share blocks across worker counts and views.
  options(rdstore.writer = NULL, rdstore.threads = 4L)
  views <- list(rows = nrow)
  first <- rd_save(mtcars, root, "default", views)
  options(rdstore.writer = "auto", rdstore.threads = 1L)
  if (native) options(rdstore.reader = "c")
  stopifnot(
    identical(backend(), expected), first$new_blocks > 0,
    rd_save(mtcars, root, "auto", views)$new_blocks == 0,
    identical(rd_read(root, "auto"), mtcars),
    identical(rd_read(root, "auto", "rows"), nrow(mtcars))
  )
  if (native) {
    options(rdstore.writer = "c", rdstore.reader = "auto")
    stopifnot(
      identical(backend(), "c"),
      rd_save(mtcars, root, "explicit", views)$new_blocks == 0
    )
  }
  options(rdstore.writer = "auto", rdstore.threads = 0L)
  stopifnot(identical(backend(), "r"), identical(rd_read(root, "default"), mtcars))
  rd_save(NULL, root, "callback")
  if (!has_rust) return(invisible(NULL))

  options(rdstore.writer = "rust", rdstore.threads = 4L)
  stopifnot(
    identical(backend(), "rust"), rd_save(NULL, root, "rust")$new_blocks == 0,
    is.null(rd_read(root, "rust"))
  )
  set.seed(73)
  x <- list(
    counts = sample.int(10000L, 2^19 + 32768L, replace = TRUE),
    text = sprintf("s%07d", seq_len(2^16)),
    values = rep(c(NA_real_, NaN, -0, Inf), 2^16),
    repeats = rep(list(rep(0, 5000)), 24L)
  )
  y <- x
  y$counts[4097L] <- -1L
  y$text[32768L] <- "a longer identifier"
  y$values[2L] <- 7
  y$repeats[[10]][1] <- -1
  views <- list(first = function(z) z$counts[1:3], labels = function(z) z$text)
  run_writer <- function(path, writer) {
    options(rdstore.writer = writer, rdstore.threads = 4L, rdstore.reuse = FALSE)
    first <- rd_save(x, path, "first", views)
    options(rdstore.threads = 1L, rdstore.reuse = TRUE)
    cold <- rd_save(x, path, "cold", views)
    options(rdstore.threads = 8L)
    same <- rd_save(x, path, "same", views)
    options(rdstore.threads = 2L)
    edit <- rd_save(y, path, "edit", views)
    options(rdstore.threads = 4L)
    again <- rd_save(y, path, "again", views)
    stopifnot(
      first$new_blocks > 64L, first$reused_raw_bytes > 0,
      identical(cold, same), same$new_blocks == 0,
      edit$new_blocks > 0, again$new_blocks == 0
    )
    list(first, cold, same, edit, again)
  }
  file_bytes <- function(path) readBin(path, "raw", file.size(path))
  for (policy in c("content", "fixed")) {
    options(rdstore.chunking = policy)
    reference <- file.path(root, policy, "c")
    path <- file.path(root, policy, "rust")
    # Compare independent stores, including compressed frames and index bytes.
    a <- run_writer(reference, "c")
    b <- run_writer(path, "rust")
    files <- list.files(path, all.files = TRUE, recursive = TRUE)
    stopifnot(
      identical(a, b),
      identical(files, list.files(reference, all.files = TRUE, recursive = TRUE))
    )
    for (file in files) {
      stopifnot(identical(
        file_bytes(file.path(reference, file)), file_bytes(file.path(path, file))
      ))
    }
    for (reader in c("auto", "c", "rust")) {
      options(rdstore.reader = reader, rdstore.threads = if (reader == "auto") 0L else 4L)
      stopifnot(
        identical(rd_read(path, "first"), x, num.eq = FALSE, single.NA = FALSE),
        identical(rd_read(path, "edit"), y, num.eq = FALSE, single.NA = FALSE),
        identical(rd_read(path, "again", "labels"), y$text)
      )
    }

    # Exchange warm cache entries and block IDs across the two writers.
    options(rdstore.writer = "c")
    stopifnot(identical(rd_save(y, path, "fromrust", views), b[[5]]))
    options(rdstore.writer = "rust")
    stopifnot(identical(rd_save(y, path, "fromc", views), b[[5]]))
    cache <- getFromNamespace("session_cache", "rdstore")
    previous <- cache$entry
    stopifnot(length(previous) >= 3L)
    snapshots <- file.path(path, "snapshots")
    blocks <- file.path(path, "blocks")
    key <- readRDS(file.path(snapshots, "edit.rds"))$full[13L]
    block <- file.path(blocks, key)
    unlink(block, expand = FALSE)
    stopifnot(dir.create(block))
    err <- tryCatch(rd_save(y, path, "invalid"), error = conditionMessage)
    stopifnot(
      identical(err, paste("Invalid block file", key)),
      !file.exists(file.path(snapshots, "invalid.rds")), identical(cache$entry, previous),
      !length(list.files(blocks, pattern = "^\\.rdstore-", all.files = TRUE))
    )
    unlink(block, recursive = TRUE, expand = FALSE)
    stopifnot(
      rd_save(y, path, "repair")$new_blocks == 1,
      identical(rd_read(path, "fromc"), y)
    )
    # If a competing publisher wins, the old cache and index must survive.
    previous <- cache$entry
    winner <- file.path(snapshots, "race.rds")
    publish_competitor <- function(z) {
      stopifnot(file.link(file.path(snapshots, "edit.rds"), winner))
      z$counts[1L]
    }
    err <- tryCatch(
      rd_save(x, path, "race", list(copy = publish_competitor)),
      error = conditionMessage
    )
    stopifnot(
      identical(err, paste0("Cannot publish ", winner)), identical(cache$entry, previous),
      identical(rd_read(path, "race"), y),
      rd_save(x, path, "retry")$new_blocks == 0
    )
  }
}

test_writers()
