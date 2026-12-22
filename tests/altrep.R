library(rdstore)

editor_index <- function(path, id) {
  readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
}

# Private ALTREP experiment. Exercise both block-local writes and the
# contiguous fallback used by the ordinary double subassignment primitive.
test_chunks <- function() {
  old <- options(rdstore.reuse = TRUE)
  on.exit(options(old))
  path <- tempfile()
  on.exit(unlink(path, recursive = TRUE), add = TRUE)
  wrap <- getFromNamespace("rd_array", "rdstore")
  replace_one <- getFromNamespace("rd_replace", "rdstore")
  for (n in c(2^17 + 1, 2^19)) {
    base <- matrix(rep(1.25, n), ncol = if (n %% 8 == 0) 8 else 1)
    prefix <- paste0("alt", n)
    rd_save(base, path, prefix)
    ref <- base
    x <- .Call(wrap, base)
    for (i in c(1, 2^17, 2^17 + 1, n)) {
      prior <- x
      value <- x[i] + i
      x <- .Call(replace_one, x, as.integer(i), value)
      stopifnot(prior[i] == ref[i], base[i] == 1.25)
      ref[i] <- value
    }
    id <- paste0(prefix, "patch")
    rd_save(x, path, id)
    stopifnot(identical(rd_read(path, id), ref))
    y <- x
    y[2, 1] <- -0
    ref[2, 1] <- -0
    stopifnot(x[2] == 1.25)
    rd_save(y, path, paste0(prefix, "pointer"))
    options(rdstore.reuse = FALSE)
    rd_save(ref, path, paste0(prefix, "normal"))
    stopifnot(
      identical(
        editor_index(path, paste0(prefix, "pointer")),
        editor_index(path, paste0(prefix, "normal"))
      ),
      identical(rd_read(path, prefix), base)
    )
    options(rdstore.reuse = TRUE)
  }
}

# Only explicitly selected matrices dispatch scalar writes to the block editor.
test_tracking <- function() {
  old <- options(rdstore.reuse = TRUE)
  on.exit(options(old))
  path <- tempfile()
  on.exit(unlink(path, recursive = TRUE), add = TRUE)
  track <- getFromNamespace("track_matrix", "rdstore")
  base <- matrix(rep(0, 2^19), ncol = 8)
  x <- list(inner = list(draws = track(base)))
  alias <- x
  views <- list(
    type = function(z) class(z$inner$draws),
    first = function(z) z$inner$draws[1]
  )
  rd_save(x, path, "start", views)
  x$inner$draws[1] <- -0
  x$inner$draws[2^17 + 1] <- NA_real_
  x$inner$draws[1, 8] <- 7L
  expected <- base
  expected[1] <- -0
  expected[2^17 + 1] <- NA_real_
  expected[1, 8] <- 7L
  rd_save(x, path, "edited", views)
  restored <- rd_read(path, "edited")
  stopifnot(
    identical(restored$inner$draws, expected, num.eq = FALSE),
    identical(rd_read(path, "edited", "type"), class(base)),
    identical(rd_read(path, "edited", "first"), -0, num.eq = FALSE),
    identical(rd_read(path, "start")$inner$draws, base),
    alias$inner$draws[1, 8] == 0, base[1, 8] == 0,
    !inherits(restored$inner$draws, "rdstore_matrix")
  )
  if (getRversion() >= "4.6.0") {
    stopifnot(inherits(x$inner$draws, "rdstore_matrix"))
  }
  # The fallback must preserve base subassignment semantics.
  for (expr in list(quote(y[, 2] <- 3), quote(y[3, ] <- 5),
                    quote(y[1:3] <- 1:3), quote(y[j = 2, i = 1] <- 4),
                    quote(y[NA_integer_] <- 3), quote(y[1] <- 1i))) {
    apply_edit <- function(y) {
      eval(expr)
      unclass(y)
    }
    stopifnot(identical(apply_edit(track(base)), apply_edit(base)))
  }
  hidden <- new.env(parent = emptyenv())
  hidden$matrix <- track(base)
  stopifnot(inherits(try(rd_save(hidden, path, "hidden"), silent = TRUE), "try-error"),
            !file.exists(file.path(path, "snapshots", "hidden.rds")))
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "normal", views)
  stopifnot(identical(editor_index(path, "edited"), editor_index(path, "normal")))
}

test_isolation <- function() {
  p <- tempfile()
  on.exit(unlink(p, recursive = TRUE))
  m <- matrix(rep(2, 2^17), ncol = 4)
  unrelated <- structure(m, class = c("rdstore_matrix", "matrix", "array"))
  test_ordinary <- function(x, id) {
    expected <- class(x)
    x[1] <- 33
    rd_save(x, p, id)
    stopifnot(identical(class(x), expected), identical(rd_read(p, id), x))
  }
  ns <- asNamespace("rdstore")
  track <- getFromNamespace("track_matrix", "rdstore")
  test_ordinary(unrelated, "before")
  stopifnot(is.null(getS3method("[<-", "rdstore_matrix", optional = TRUE)))
  if (!exists("rd_array", ns, inherits = FALSE)) {
    stopifnot(inherits(try(track(m), silent = TRUE), "try-error"))
    return(FALSE)
  }
  editor <- track(m)
  test_ordinary(unrelated, "after")
  class(unrelated) <- structure(class(unrelated), .rdstore_editor = TRUE)
  test_ordinary(unrelated, "unrelated")
  if (requireNamespace("data.table", quietly = TRUE)) {
    x <- data.table::data.table(a = rep(10, 2^17))
    data.table::setattr(x$a, "dim", c(131072L, 1L))
    alias <- track(x$a)
    data.table::set(x, i = 1L, j = "a", value = 45)
    stopifnot(x$a[1] == 45, alias[1] == 10)
  }
  for (id in c("direct", "arithmetic", "serialized", "converted")) {
    y <- switch(id,
      direct = editor,
      arithmetic = editor + 1,
      serialized = unserialize(serialize(editor, NULL)),
      converted = {
        z <- editor
        z[[1]] <- 3i
        z
      }
    )
    rd_save(y, p, id)
    stopifnot(identical(rd_read(p, id), unclass(y)))
    env <- new.env(parent = emptyenv())
    env$matrix <- y
    for (kind in c("env", "attribute")) {
      x <- if (kind == "env") env else structure(1, matrix = y)
      name <- paste(id, kind, sep = "-")
      stopifnot(
        inherits(try(rd_save(x, p, name), silent = TRUE), "try-error"),
        !file.exists(file.path(p, "snapshots", paste0(name, ".rds")))
      )
    }
  }
  TRUE
}

if (test_isolation()) {
  test_chunks()
  test_tracking()
}
