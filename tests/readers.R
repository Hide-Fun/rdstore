library(rdstore)

test_readers <- function() {
  old <- options(
    rdstore.reader = NULL, rdstore.threads = 4L, rdstore.chunking = "fixed"
  )
  path <- tempfile("readers-\u83cc-")
  on.exit({
    options(old)
    unlink(path, recursive = TRUE, expand = FALSE)
  })
  read_error <- function(id) {
    tryCatch({
      rd_read(path, id)
      NULL
    }, error = conditionMessage)
  }
  backend <- getFromNamespace("reader_backend", "rdstore")
  native <- .Call(getFromNamespace("native_available", "rdstore"))
  has_rust <- .Call(getFromNamespace("rust_available", "rdstore"))
  expected <- if (has_rust) "rust" else if (native) "c" else "r"
  stopifnot(identical(backend(), expected))
  rd_save(NULL, path, "null")
  rd_save(mtcars, path, "cars", list(rows = nrow))
  stopifnot(
    identical(rd_read(path, "cars"), mtcars),
    identical(rd_read(path, "cars", "rows"), nrow(mtcars))
  )
  options(rdstore.reader = "auto", rdstore.threads = 1L)
  stopifnot(identical(backend(), expected))
  if (native) {
    options(rdstore.reader = "c")
    stopifnot(identical(backend(), "c"), identical(rd_read(path, "cars"), mtcars))
  }
  for (bad in list(NA_character_, "", "other", c("c", "rust"), 1L)) {
    options(rdstore.reader = bad)
    stopifnot(!is.null(read_error("null")))
  }
  for (reader in c("c", "rust")) {
    options(rdstore.reader = reader, rdstore.threads = 0L)
    stopifnot(!is.null(read_error("null")))
  }
  options(rdstore.reader = "auto")
  stopifnot(identical(backend(), "r"), is.null(rd_read(path, "null")))
  options(rdstore.reader = "rust", rdstore.threads = 4L)
  if (!has_rust) {
    stopifnot(!is.null(read_error("null")))
    return(invisible(NULL))
  }

  # Cross the short-block probe and leave other workers busy on failures.
  set.seed(34)
  x <- sample.int(10000L, 2^19, replace = TRUE)
  rd_save(x, path, "large", list(first = function(z) z[1]))
  blocks <- file.path(path, "blocks")
  snapshots <- file.path(path, "snapshots")
  idx <- readRDS(file.path(snapshots, "large.rds"))
  stopifnot(length(idx$full) >= 64L, identical(rd_read(path, "large"), x))
  key <- idx$full[13]
  file <- file.path(blocks, key)
  original <- readBin(file, "raw", file.size(file))
  writeBin(memCompress(as.raw(1), "zstd"), file)
  stopifnot(
    identical(read_error("large"), paste("Corrupt block", key)),
    identical(rd_read(path, "large", "first"), x[1])
  )
  writeBin(raw(), file)
  missing <- paste("Missing or oversized block", key)
  stopifnot(identical(read_error("large"), missing))
  unlink(file)
  stopifnot(identical(read_error("large"), missing), dir.create(file))
  stopifnot(identical(read_error("large"), missing))
  unlink(file, recursive = TRUE)
  writeBin(original, file)
  stopifnot(identical(rd_read(path, "large"), x))

  # Check both ends of the stream, including errors raised by R itself.
  invalid <- function(ids, expected = NULL) {
    idx$full <- ids
    writeBin(serialize(idx, NULL, version = 3), file.path(snapshots, "invalid.rds"))
    msg <- read_error("invalid")
    stopifnot(!is.null(msg), is.null(expected) || identical(msg, expected))
  }
  invalid(idx$full[-length(idx$full)], "Missing block ID")
  invalid(c(idx$full, key), "Trailing blocks")
  invalid(character())
  invalid(strrep("z", 64L))
  store_bytes <- function(bytes) {
    bad_key <- digest::digest(bytes, algo = "blake3", serialize = FALSE)
    writeBin(memCompress(bytes, "zstd"), file.path(blocks, bad_key))
    bad_key
  }
  invalid(c(store_bytes(charToRaw("!\n")), idx$full))
  invalid(store_bytes(c(serialize(NULL, NULL), as.raw(0L))), "Trailing bytes")
  huge <- store_bytes(raw(2^20 + 1L))
  invalid(huge, paste("Invalid block", huge))
  stopifnot(identical(rd_read(path, "large"), x), is.null(rd_read(path, "null")))

  # The native boundary validates byte length and alphabet independently.
  rust <- getFromNamespace("rust_read", "rdstore")
  for (bad in list(NA_character_, "short", strrep(".", 64L), strrep("a", 65L))) {
    msg <- tryCatch(.Call(rust, blocks, bad, 1L), error = conditionMessage)
    stopifnot(startsWith(msg, "Invalid block ID"))
  }
}

test_readers()
