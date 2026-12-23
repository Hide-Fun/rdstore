library(rdstore)

test_chunking <- function() {
  old <- options(rdstore.chunking = "auto", rdstore.reuse = TRUE, rdstore.threads = 4L)
  root <- tempfile()
  on.exit({
    options(old)
    unlink(root, recursive = TRUE)
  })
  snapshots <- function(path, id) {
    readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
  }

  # An unmarked snapshots directory predates content-defined boundaries.
  # Derive its expected keys directly from the original 32 KiB layout.
  legacy <- file.path(root, "legacy")
  current <- file.path(root, "current")
  dir.create(file.path(legacy, "snapshots"), recursive = TRUE)
  ids <- sprintf("id%010d", seq_len(2^17))
  bytes <- serialize(ids, NULL, version = 3)
  fixed <- vapply(seq(1L, length(bytes), by = 32768L), function(i) {
    part <- bytes[i:min(i + 32767L, length(bytes))]
    digest::digest(part, algo = "blake3", serialize = FALSE)
  }, character(1))
  views <- list(copy = identity)
  rd_save(ids, legacy, "before", views)
  rd_save(ids, current, "first", views)
  first <- snapshots(current, "first")
  stopifnot(
    identical(snapshots(legacy, "before")$full, fixed),
    !identical(first$full, fixed), identical(first$full, first$views$copy),
    first$version == 1L
  )
  options(rdstore.chunking = "content")
  rd_save(ids, legacy, "override", views)
  options(rdstore.chunking = "fixed")
  rd_save(ids, current, "override", views)
  other <- file.path(root, "fixed")
  rd_save(ids, other, "first")
  options(rdstore.chunking = "auto", rdstore.threads = 0L)
  stopifnot(
    identical(snapshots(legacy, "override"), first),
    identical(snapshots(current, "override")$full, fixed),
    rd_save(ids, legacy, "again")$new_blocks == 0,
    rd_save(ids, current, "again")$new_blocks == 0,
    rd_save(ids, other, "again")$new_blocks == 0,
    identical(snapshots(legacy, "again")$full, fixed),
    identical(snapshots(current, "again")$full, first$full),
    identical(snapshots(other, "again")$full, fixed),
    identical(rd_read(legacy, "before"), ids),
    identical(rd_read(legacy, "override", "copy"), ids),
    identical(rd_read(current, "override"), ids)
  )
  for (bad in list("", "unknown", NA_character_, TRUE, c("fixed", "content"))) {
    options(rdstore.chunking = bad)
    stopifnot(
      inherits(try(rd_save(ids, current, "bad"), silent = TRUE), "try-error"),
      !file.exists(file.path(current, "snapshots", "bad.rds"))
    )
  }
  options(rdstore.chunking = "auto")

  # A length change must preserve a substantial identical suffix. The
  # callback backend must reproduce the same boundaries without a cache.
  check_shift <- function(label, x, y, minimum = 0.3) {
    path <- file.path(root, label)
    options(rdstore.threads = 4L, rdstore.reuse = TRUE)
    rd_save(x, path, "old")
    change <- rd_save(y, path, "edit")
    same <- rd_save(y, path, "same")
    a <- snapshots(path, "old")$full
    b <- snapshots(path, "edit")$full
    n <- ceiling(min(length(a), length(b)) * minimum)
    stopifnot(
      change$new_blocks > 0, change$new_blocks <= 6,
      same$new_blocks == 0, identical(snapshots(path, "same")$full, b),
      identical(tail(a, n), tail(b, n)),
      identical(rd_read(path, "edit"), y), identical(rd_read(path, "old"), x)
    )
    options(rdstore.threads = 0L, rdstore.reuse = FALSE)
    reference <- rd_save(y, path, "uncached")
    stopifnot(
      reference$new_blocks == 0, identical(snapshots(path, "uncached")$full, b),
      identical(rd_read(path, "same"), y),
      reference$reused_raw_bytes == length(serialize(y, NULL, version = 3))
    )
  }

  set.seed(31)
  raw_data <- as.raw(sample.int(256L, 2^21, replace = TRUE) - 1L)
  counts <- sample.int(10000L, 2^19, replace = TRUE)
  values <- runif(2^19)
  changed <- replace(ids, length(ids) / 2, "longer-sample-1234567")
  check_shift("strings", ids, changed)
  check_shift("rows", ids, append(ids, "extra", length(ids) / 2))
  check_shift(
    "names", setNames(rep(1L, length(ids)), ids),
    setNames(rep(1L, length(ids)), changed)
  )
  check_shift("raw", raw_data, append(raw_data, as.raw(73), 2^20))
  check_shift("integer", counts, append(counts, 42L, 2^18))
  check_shift("double", values, append(values, 3.14, 2^17))
  check_shift("prefix", list("longer note", counts), list("x", counts), 0.9)
  check_shift("nested", list(ids, counts, raw_data), list(changed, counts, raw_data), 0.65)

  # Consecutive groups can move by different amounts. Reuse past an
  # insertion, a large-string transition and a deletion in one stream.
  edits <- ids
  edits[c(4096L, 32769L, 65536L)] <- c("a longer identifier", strrep("x", 32768), "")
  mixed <- file.path(root, "multiple")
  options(rdstore.threads = 1L, rdstore.reuse = TRUE)
  rd_save(list(ids, counts), mixed, "start")
  rd_save(list(edits, counts), mixed, "edited")
  rd_save(list(ids, counts), mixed, "restored")
  options(rdstore.threads = 0L)
  rd_save(list(edits, counts), mixed, "reference")
  stopifnot(
    identical(snapshots(mixed, "start"), snapshots(mixed, "restored")),
    identical(snapshots(mixed, "edited"), snapshots(mixed, "reference")),
    identical(rd_read(mixed, "edited"), list(edits, counts))
  )
}

test_chunking()
