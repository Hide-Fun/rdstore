library(rdstore)

test_small <- function() {
  old <- options(rdstore.reuse = FALSE, rdstore.chunking = "auto")
  root <- tempfile("small-[store]-")
  on.exit({
    options(old)
    unlink(root, recursive = TRUE, expand = FALSE)
  })
  path <- file.path(root, "nested", "store")
  failed <- function(expr) inherits(try(expr, silent = TRUE), "try-error")
  for (id in list(
    NULL, 1L, NA_character_, character(), c("one", "two"), "", ".a", "-a", "_a",
    "x/y", "x\\y", "a b", "x\n", "x\u00e9", strrep("a", 101)
  )) {
    stopifnot(
      failed(rd_save(1L, path, id)),
      failed(rd_info(path, id)),
      failed(rd_read(path, id))
    )
  }
  stopifnot(!dir.exists(root))

  longest <- paste0("0", strrep("aZ9._-", 16), "end")
  stopifnot(nchar(longest) == 100L)
  first <- rd_save(mtcars, path, longest)
  again <- rd_save(mtcars, path, "B")
  snapshots <- file.path(path, "snapshots")
  blocks <- file.path(path, "blocks")
  small_index <- function(id) readRDS(file.path(snapshots, paste0(id, ".rds")))
  stopifnot(
    file.size(file.path(path, ".rdstore-content-v1")) == 0,
    first$new_blocks == 1, again$new_blocks == 0,
    again$reused_raw_bytes == length(serialize(mtcars, NULL, version = 3)),
    again$added_bytes == file.size(file.path(snapshots, "B.rds")),
    first$added_bytes - again$added_bytes == rd_info(path, "B")$full_bytes,
    identical(small_index(longest), small_index("B")), identical(rd_read(path, longest), mtcars)
  )

  # Reject duplicate IDs before forcing the input. The final publication
  # must also be exclusive if another writer wins during view evaluation.
  err <- tryCatch(rd_save(stop("forced"), path, "B"), error = conditionMessage)
  stopifnot(identical(err, "Snapshot already exists"))
  save_winner <- function(x) {
    rd_save("winner", path, "race")
    x
  }
  err <- tryCatch(
    rd_save("loser", path, "race", list(copy = save_winner)),
    error = conditionMessage
  )
  stopifnot(
    identical(err, paste0("Cannot publish ", file.path(snapshots, "race.rds"))),
    identical(rd_read(path, "race"), "winner")
  )

  # Neither filling the prefix nor growing past it should introduce a cut.
  # Pin the whole-block key independently of the streaming implementation.
  overhead <- length(serialize(raw(), NULL, version = 3))
  for (size in c(4096L + (-1:1), 32768L + (-1:1))) {
    x <- as.raw(seq_len(size - overhead) %% 256L)
    bytes <- serialize(x, NULL, version = 3)
    stopifnot(length(bytes) == size)
    for (mode in c("content", "fixed")) {
      options(rdstore.chunking = mode)
      ids <- paste(mode, size, c("native", "r"), sep = "-")
      options(rdstore.threads = 4L)
      rd_save(x, path, ids[1], list(copy = identity))
      options(rdstore.threads = 0L)
      same <- rd_save(x, path, ids[2], list(copy = identity))
      idx <- small_index(ids[1])
      stopifnot(
        identical(idx, small_index(ids[2])), identical(idx$full, idx$views$copy),
        same$new_blocks == 0, same$reused_raw_bytes == 2 * size,
        identical(rd_read(path, ids[1]), x), identical(rd_read(path, ids[2], "copy"), x)
      )
      if (size <= 32768L) {
        key <- digest::digest(bytes, algo = "blake3", serialize = FALSE)
        stopifnot(identical(idx$full, key))
      }
    }
  }
  stopifnot(!length(list.files(c(blocks, snapshots), "^\\.rdstore-", all.files = TRUE)))
}

test_small()
