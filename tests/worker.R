library(rdstore)

test_worker_process <- function() {
  if (!.Call(getFromNamespace("rust_available", "rdstore"))) {
    return(invisible(NULL))
  }
  old <- options(
    rdstore.writer = "auto", rdstore.reader = "auto",
    rdstore.threads = 4L, rdstore.reuse = TRUE
  )
  root <- tempfile("rdstore worker ")
  cwd <- getwd()
  mask <- Sys.umask()
  setup <- getFromNamespace("rust_setup", "rdstore")
  worker <- system.file(
    "bin", .Platform$r_arch, "rdstore-worker", package = "rdstore", mustWork = TRUE
  )
  on.exit({
    setwd(cwd)
    Sys.umask(mask)
    options(old)
    .Call(setup, worker, tempdir())
    unlink(root, recursive = TRUE, expand = FALSE)
  })

  # A reused process must follow changes to R's directory and file mask.
  dirs <- file.path(root, c("a", "b"))
  for (dir in dirs) stopifnot(dir.create(dir, recursive = TRUE))
  setwd(dirs[1L])
  rd_save(mtcars, "store", "original")
  setwd(dirs[2L])
  Sys.umask("0077")
  x <- rep(c(1, -0, NA_real_), length.out = 2^18)
  rd_save(x, "store", "original")
  blocks <- list.files("store/blocks", full.names = TRUE)
  stopifnot(
    length(blocks) > 0L,
    all(file.mode(blocks) == file.mode("store/snapshots/original.rds")),
    identical(rd_read("store", "original"), x),
    identical(rd_read(file.path(dirs[1L], "store"), "original"), mtcars)
  )

  # Simulate an executable that exits without replying. Neither the old
  # index nor the session cache may be replaced on transport failure.
  fail <- Sys.which("false")
  if (!nzchar(fail)) return(invisible(NULL))
  # A missing program at launch can be handled before sending any data.
  missing <- file.path(root, "unavailable")
  stopifnot(file.symlink(unname(fail), missing), .Call(setup, missing, tempdir()))
  unlink(missing, expand = FALSE)
  stopifnot(
    identical(getFromNamespace("writer_backend", "rdstore")(), "c"),
    identical(getFromNamespace("reader_backend", "rdstore")(), "c"),
    identical(rd_read("store", "original"), x),
    rd_save(x, "store", "fallback")$new_blocks == 0
  )
  cache <- getFromNamespace("session_cache", "rdstore")
  previous <- cache$entry
  y <- x
  y[100L] <- 17
  stopifnot(.Call(setup, unname(fail), tempdir()))
  write_error <- tryCatch(rd_save(y, "store", "next"), error = conditionMessage)
  read_error <- tryCatch(rd_read("store", "original"), error = conditionMessage)
  stopifnot(
    identical(write_error, "Rust worker process stopped unexpectedly"),
    identical(read_error, write_error),
    !file.exists("store/snapshots/next.rds"), identical(cache$entry, previous)
  )
  stopifnot(.Call(setup, worker, tempdir()))
  rd_save(y, "store", "next")
  stopifnot(
    identical(rd_read("store", "original"), x),
    identical(rd_read("store", "next"), y)
  )
}

test_worker_process()
