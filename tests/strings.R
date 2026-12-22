library(rdstore)

test_strings <- function() {
  old <- options(rdstore.threads = 4L, rdstore.reuse = TRUE, rdstore.reuse_mib = 64L)
  path <- tempfile()
  on.exit({
    options(old)
    unlink(path, recursive = TRUE)
  })
  native <- getFromNamespace("codec_threads", "rdstore")() > 0L
  cache <- getFromNamespace("session_cache", "rdstore")
  string_index <- function(id) {
    readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
  }

  # Compare cold, warm and edited streams to the independent R backend.
  # Comparing IDs also catches encoding differences hidden by identical().
  check <- function(id, x, y, entries = 1L) {
    ref <- paste0(id, "-ref")
    edit <- paste0(id, "-edit")
    hit <- paste0(id, "-hit")
    options(rdstore.threads = 0L)
    rd_save(x, path, ref)
    options(rdstore.threads = 4L)
    rd_save(x, path, id)
    if (native) stopifnot(length(cache$entry) == entries)
    stopifnot(rd_save(x, path, hit)$new_blocks == 0)
    rd_save(y, path, edit)
    rd_save(y, path, paste0(edit, "-hit"))
    options(rdstore.threads = 0L)
    rd_save(y, path, paste0(edit, "-ref"))
    stopifnot(
      identical(string_index(id), string_index(ref)),
      identical(string_index(hit), string_index(ref)),
      identical(string_index(edit), string_index(paste0(edit, "-ref"))),
      identical(string_index(edit), string_index(paste0(edit, "-hit"))),
      identical(rd_read(path, hit), x), identical(rd_read(path, edit), y)
    )
  }

  # Exactly 1 MiB of serialized records, plus the private element references.
  empty <- rep("", 2^17)
  check("minimum", empty, replace(empty, 4096L, NA_character_))
  check("short", empty[-1L], empty, 0L)
  options(rdstore.reuse_mib = 1L)
  check("budget", empty, empty, 0L)
  options(rdstore.reuse_mib = 64L)
  check("deferred", as.character(seq_len(2^17)), empty, 0L)

  x <- rep(c("abcdef", "sample", "marker"), length.out = 2^17 + 1L)
  y <- x
  y[c(1L, 4096L, 4097L, 8192L, length(x))] <- "edited"
  check("boundary", x, y)
  y[4096L] <- "longer"
  y[4097L] <- "a longer string"
  check("shift", x, y)
  check("resize", x, c(x, NA_character_))
  check("reorder", list(x, rev(x)), list(rev(x), x), 2L)
  check("prefix", list(raw(32717), x), list(raw(32718), x))
  check("attributes", structure(x, unit = "x"), structure(x, unit = "new"))
  check("mixed", list(empty, raw(2^20), x), list(empty, raw(2^20), y), 3L)
  check(
    "slot",
    methods::new("classPrototypeDef", object = x),
    methods::new("classPrototypeDef", object = y)
  )

  # The same bytes can carry different encoding marks.
  latin <- rawToChar(as.raw(0xe9))
  Encoding(latin) <- "latin1"
  bytes <- latin
  Encoding(bytes) <- "bytes"
  x[8193] <- latin
  check("encoding", x, replace(x, 8193, bytes))
  stopifnot(!identical(string_index("encoding"), string_index("encoding-edit")))

  # A large callback interrupts the 32 KiB stream, even when its group's
  # total length stays the same. Also cover a large final string.
  x[4095:4096] <- strrep("a", c(32768L, 32767L))
  y <- x
  y[4095:4096] <- rev(x[4095:4096])
  check("runs", x, y)
  check("last", c(x, strrep("b", 2^20 + 1L)), x)
  check("single", strrep("x", 2^20 - 8L), strrep("z", 2^20 - 8L))

  if (native) {
    options(rdstore.threads = 1L)
    rd_save(x, path, "source")
    key <- cache$entry[[1]][[2]][[5]]
    block <- file.path(path, "blocks", key)
    unlink(block)
    stopifnot(rd_save(x, path, "repair")$new_blocks == 1,
              identical(rd_read(path, "source"), x))
    writeBin(memCompress(as.raw(1), "zstd"), block)
    err <- tryCatch(rd_read(path, "repair"), error = conditionMessage)
    stopifnot(identical(err, paste("Corrupt block", key)))
    unlink(block)
  }

  if (requireNamespace("data.table", quietly = TRUE)) {
    options(rdstore.threads = 4L)
    tab <- data.table::data.table(id = x)
    views <- list(first = function(z) z$id[1])
    rd_save(tab, path, "old", views)
    data.table::set(
      tab, i = c(1L, 4096L, 8193L), j = "id",
      value = c("update", NA_character_, bytes)
    )
    rd_save(tab, path, "updated", views)
    options(rdstore.threads = 0L)
    rd_save(tab, path, "normal", views)
    stopifnot(
      identical(string_index("updated"), string_index("normal")),
      identical(rd_read(path, "old")$id, x),
      identical(rd_read(path, "updated")$id, tab$id),
      identical(rd_read(path, "updated", "first"), "update")
    )
  }
}

test_strings()
