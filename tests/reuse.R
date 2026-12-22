library(rdstore)

reuse_fit <- lm(mpg ~ wt + cyl, data = mtcars)
cache <- getFromNamespace("session_cache", "rdstore")
has_native <- getFromNamespace("codec_threads", "rdstore")() > 0L

with_store <- function(test) {
  old <- options(rdstore.reuse = TRUE, rdstore.reuse_mib = 64L, rdstore.threads = 4L)
  path <- tempfile()
  on.exit({
    options(old)
    unlink(path, recursive = TRUE)
  })
  idx <- function(id) readRDS(file.path(path, "snapshots", paste0(id, ".rds")))
  test(path, idx)
}

# Session reuse must reproduce the normal index, including metadata and views.
test_session <- function(path, idx) {
  x <- reuse_fit
  v <- list(beta = coef, vcov = vcov)
  x$draws <- matrix(rep(0.25, 2^18), ncol = 8)
  rd_save(x, path, "original", v)
  if (has_native) stopifnot(length(cache$entry) == 1L)
  same <- rd_save(x, path, "same", v)
  stopifnot(
    same$new_blocks == 0,
    identical(idx("original"), idx("same")),
    identical(rd_read(path, "same"), x)
  )
  x$coefficients[1] <- 99
  changed <- rd_save(x, path, "changed", v)
  stopifnot(
    changed$new_blocks == 2,
    identical(rd_read(path, "changed", "beta"), coef(x)),
    identical(rd_read(path, "changed"), x),
    !identical(rd_read(path, "original", "beta"), coef(x))
  )
  options(rdstore.reuse = FALSE)
  check <- rd_save(x, path, "check", v)
  stopifnot(is.null(cache$entry), check$new_blocks == 0,
            identical(idx("changed"), idx("check")))

  options(rdstore.reuse = TRUE)
  rd_save(x, path, "warm")
  # Missing files must be recreated even on a cache hit.
  unlink(file.path(path, "blocks", idx("warm")$full[2]))
  repair <- rd_save(x, path, "repair")
  stopifnot(repair$new_blocks == 1, identical(rd_read(path, "warm"), x))
  x$draws[1] <- -2
  x$draws[length(x$draws)] <- -3
  rd_save(x, path, "mutated")
  stopifnot(identical(rd_read(path, "mutated"), x),
            rd_read(path, "warm")$draws[1] == 0.25)

  e <- new.env(parent = emptyenv())
  e$draws <- x$draws
  x$extra <- e
  rd_save(x, path, "shared")
  stopifnot(identical(rd_read(path, "shared")$extra$draws, x$draws))
  # The same array reached via an environment stays on the normal path.
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "sharedReference")
  stopifnot(identical(idx("shared"), idx("sharedReference")))
  options(rdstore.reuse = TRUE)
  rd_save(x, path, "sharedCold")
  if (has_native) stopifnot(length(cache$entry) == 1L)
  e$draws[1] <- 42
  rd_save(x, path, "shared2")
  stopifnot(rd_read(path, "shared2")$extra$draws[1] == 42)

  # Shift the vector header across the 32 KiB block boundary. Include
  # both an exact XDR chunk multiple and a short final chunk.
  for (n in c(8096L * 17L, 2^17 + 1L)) {
    y <- list(raw(32725), rep(0.5, n))
    id <- paste0("edge", n)
    rd_save(y, path, id)
    if (has_native) stopifnot(length(cache$entry) == 1L)
    rd_save(y, path, paste0(id, "hit"))
    options(rdstore.reuse = FALSE)
    rd_save(y, path, paste0(id, "check"))
    stopifnot(identical(idx(paste0(id, "hit")), idx(paste0(id, "check"))))
    options(rdstore.reuse = TRUE)
  }
}

# Equal sizes, nested aliases, reordering and mixed cache hits and misses.
test_nested <- function(path, idx) {
  a <- matrix(rep(1, 2^18), ncol = 8)
  b <- array(rep(2, 2^18), c(256, 256, 4))
  x <- list(raw(32725), left = list(a, list(b)), right = list(a, rep(3, 2^18)))
  views <- list(value = function(z) z$left[[2]][[1]][1])
  verify <- function(id) {
    stats <- rd_save(x, path, id, views)
    if (has_native) stopifnot(length(cache$entry) == 4L)
    stopifnot(
      identical(rd_read(path, id), x),
      identical(rd_read(path, id, "value"), views$value(x))
    )
    stats
  }
  verify("cold")
  stopifnot(verify("hit")$new_blocks == 0, identical(idx("cold"), idx("hit")))
  x$left[[2]][[1]][1] <- 12
  x$right[[1]][length(a)] <- 13
  verify("mixed")
  stopifnot(verify("again")$new_blocks == 0, identical(idx("mixed"), idx("again")))
  x <- x[c(3, 1, 2)]
  verify("moved")
  options(rdstore.reuse = FALSE)
  ref <- rd_save(x, path, "reference", views)
  stopifnot(ref$new_blocks == 0, identical(idx("moved"), idx("reference")),
            identical(rd_read(path, "cold", "value"), 2))
}

# A changed vector can reuse equal blocks, including after a previous edit.
# Compare complete v1 indexes to catch signed-zero and NaN payload changes.
test_edits <- function(path, idx) {
  x <- matrix(rep(0, 2^19), ncol = 8)
  x[1 + 0:3 * 2^17] <- 1:4
  rd_save(x, path, "base")
  locations <- c(2, 2^17, 2^17 + 1, 2^18 + 2, length(x) - 1, length(x))
  values <- c(-0, NA_real_, NaN, Inf, -Inf, -0)
  for (i in seq_along(values)) {
    x[locations[i]] <- values[i]
    id <- paste0("change", i)
    stats <- rd_save(x, path, id)
    stopifnot(stats$new_blocks == 1,
              identical(x, rd_read(path, id), num.eq = FALSE, single.NA = FALSE))
  }
  stopifnot(rd_save(x, path, "same")$new_blocks == 0)
  dim(x) <- c(1024L, 512L)
  rd_save(x, path, "reshape")
  options(rdstore.reuse = FALSE)
  ref <- rd_save(x, path, "full")
  stopifnot(ref$new_blocks == 0, identical(idx("reshape"), idx("full")),
            identical(idx("same"), idx("change6")))
}

test_limits <- function(path, idx) {
  options(rdstore.reuse_mib = 1L)
  x <- list(rep(0, 2^17), rep(1, 2^17))
  rd_save(x, path, "limited")
  if (has_native) stopifnot(length(cache$entry) == 1L)
  options(rdstore.reuse_mib = 256L)
  rd_save(x, path, "expanded")
  if (has_native) {
    stopifnot(length(cache$entry) == 2L)
    for (limit in list(NA_real_, 0, 1.5, 257, Inf, "1", 1:2)) {
      options(rdstore.reuse_mib = limit)
      stopifnot(inherits(try(rd_save(x, path, "bad"), silent = TRUE), "try-error"),
                !file.exists(file.path(path, "snapshots", "bad.rds")))
    }
  }
}

# A caller may mutate an entire column without replacing the R object.
# Check both the cached body and the suffix that shares a metadata block.
test_reference_updates <- function(path, idx) {
  x <- data.table::data.table(a = rep(1, 2^18 + 1L))
  views <- list(first = function(z) z$a[1])
  rd_save(x, path, "old", views)
  data.table::set(x, i = c(1L, nrow(x)), j = "a", value = c(42, 43))
  rd_save(x, path, "new", views)
  stopifnot(
    identical(rd_read(path, "old")$a, rep(1, nrow(x))),
    identical(rd_read(path, "new")$a, x$a),
    identical(rd_read(path, "new", "first"), 42),
    !identical(idx("new")$full, idx("old")$full)
  )
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "reference", views)
  stopifnot(identical(idx("new"), idx("reference")))

  options(rdstore.reuse = TRUE)
  rd_save(x$a, path, "vector")
  data.table::set(x, i = c(2L, nrow(x)), j = "a", value = c(55, 66))
  rd_save(x$a, path, "updated")
  stopifnot(identical(rd_read(path, "updated"), x$a))
  options(rdstore.threads = 0L)
  rd_save(x$a, path, "callback")
  stopifnot(is.null(cache$entry), identical(idx("updated"), idx("callback")))
}

test_publication <- function(path, idx) {
  x <- rep(0, 2^18)
  rd_save(x, path, "first")
  old <- cache$entry
  x[1] <- 1
  # Simulate a competing publisher winning after the initial existence check.
  index_file <- file.path(path, "snapshots", "race.rds")
  race <- function(z) {
    stopifnot(file.link(file.path(path, "snapshots", "first.rds"), index_file))
    z[1]
  }
  err <- tryCatch(rd_save(x, path, "race", list(a = race)), error = conditionMessage)
  stopifnot(
    identical(err, paste0("Cannot publish ", index_file)),
    identical(cache$entry, old),
    identical(idx("race"), idx("first"))
  )
  rd_save(x, path, "retry")
  stopifnot(identical(rd_read(path, "retry"), x))

  # A cached ID cannot bypass file-type checks or read-time verification.
  key <- idx("retry")$full[[2]]
  block <- file.path(path, "blocks", key)
  unlink(block)
  stopifnot(dir.create(block))
  err <- tryCatch(rd_save(x, path, "invalid"), error = conditionMessage)
  stopifnot(
    identical(err, paste("Invalid block file", key)),
    !file.exists(file.path(path, "snapshots", "invalid.rds"))
  )
  unlink(block, recursive = TRUE)
  stopifnot(rd_save(x, path, "repair")$new_blocks == 1)
  writeBin(memCompress(as.raw(1), "zstd"), block)
  err <- tryCatch(rd_read(path, "repair"), error = conditionMessage)
  stopifnot(identical(err, paste("Corrupt block", key)))
}

# Equal samples can belong to different arrays. Consecutive identical blocks
# may share private storage but a later edit must only change one occurrence.
test_repeated <- function(path, idx) {
  a <- rep(5, 4 * 2^17)
  b <- a
  b[2] <- 10
  rd_save(list(a, b), path, "start")
  x <- list(b, a)
  x[[2]][2^16 + 1] <- 11
  x[[2]][3 * 2^17 + 1] <- 12
  rd_save(x, path, "moved")
  x[[1]][] <- 0
  rd_save(x, path, "replace")
  x[[1]][2^17 + 1] <- 1
  rd_save(x, path, "edit")
  stopifnot(
    identical(rd_read(path, "start"), list(a, b)),
    identical(rd_read(path, "moved")[[1]], b),
    identical(rd_read(path, "replace")[[1]], rep(0, length(a))),
    identical(rd_read(path, "edit"), x)
  )
  other <- file.path(path, "other")
  rd_save(x, other, "new")
  stopifnot(identical(rd_read(other, "new"), x))
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "normal")
  stopifnot(identical(idx("edit"), idx("normal")))
}

test_eligibility <- function(path, idx) {
  a <- rep(3, 2^17)
  x <- list(
    rep(1, 2^17 - 1),
    raw(2^20 - 1L),
    structure(seq_len(2^18), unit = "m"),
    as.double(seq_len(2^17)),
    a
  )
  for (i in seq_len(32L)) x[[5]] <- list(x[[5]])
  original <- x
  rd_save(x, path, "skip")
  stopifnot(is.null(cache$entry))
  x[[5]] <- x[[5]][[1]]
  rd_save(x, path, "eligible")
  if (has_native) stopifnot(length(cache$entry) == 1L)
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "reference")
  # On R 4.5 identical() can materialize a wrapped sequence. Check values
  # only after testing eligibility and the original serialized layout.
  stopifnot(
    identical(idx("eligible"), idx("reference")),
    identical(rd_read(path, "skip"), original)
  )
}

# Equal disk keys alone do not establish an in-memory cache hit. Where
# memory profiling is available, verify that private blocks are shared.
same_block <- function(x, y) {
  if (!capabilities("profmem")) return(invisible(NULL))
  a <- tracemem(x)
  b <- tracemem(y)
  untracemem(x)
  untracemem(y)
  stopifnot(identical(a, b))
}

test_types <- function(path, idx) {
  a <- rep(c(0, -0, NaN, NA_real_), 2^15)
  z <- complex(real = a, imaginary = rev(a))
  # Include a suffix sharing a block with attributes and an unaligned raw tail.
  x <- list(
    structure(a, unit = "m"),
    structure(a, class = "custom"),
    structure(rep(0, 2^17), class = "Date"),
    factor(rep(1:2, 2^17)),
    rep(c(TRUE, FALSE, NA), length.out = 2^18),
    c(z, 1 + 2i),
    raw(2^20 + 3L),
    rep(c(NA_character_, "", "category"), 2^15)
  )
  original <- serialize(x, NULL, version = 3)
  rd_save(x, path, "cold")
  first <- cache$entry
  rd_save(x, path, "warm")
  if (has_native) {
    stopifnot(length(first) == length(x), length(cache$entry) == length(x))
    for (i in seq_along(x)) {
      same_block(first[[i]][[1]][[1]], cache$entry[[i]][[1]][[1]])
    }
  }
  stopifnot(
    identical(original, serialize(x, NULL, version = 3)),
    identical(idx("cold"), idx("warm")),
    identical(rd_read(path, "warm"), x, num.eq = FALSE, single.NA = FALSE)
  )
  attr(x[[1]], "unit") <- "s"
  class(x[[2]]) <- "replacement"
  x[[3]][1] <- as.Date("2021-01-01")
  levels(x[[4]]) <- c("a", "b")
  x[[5]][8192] <- NA
  x[[6]][c(1, 2^16, 2^16 + 1, length(x[[6]]))] <- c(
    3 + 4i, complex(real = -0, imaginary = NaN), NA_complex_, -1i
  )
  x[[7]][c(1, 32768, length(x[[7]]))] <- as.raw(255L)
  rd_save(x, path, "edited")
  rd_save(x, path, "repeat")
  options(rdstore.threads = 0L)
  rd_save(x, path, "reference")
  stopifnot(
    identical(idx("edited"), idx("reference")),
    identical(idx("repeat"), idx("reference")),
    identical(rd_read(path, "edited"), x, num.eq = FALSE, single.NA = FALSE),
    identical(serialize(rd_read(path, "cold"), NULL, version = 3), original)
  )
}

test_containers <- function(path, idx) {
  a <- rep(3, 2^17)
  b <- rep(1L, 2^18)
  ref <- new.env(parent = emptyenv())
  ref$data <- a
  ref$self <- ref
  x <- methods::new("classPrototypeDef", object = structure(
    list(
      methods::new("namedList", list(a = a)),
      as.expression(list(b, quote(unbound))),
      ref
    ),
    extra = list(raw(2^20)), shared = ref
  ))
  rd_save(x, path, "first")
  if (has_native) stopifnot(length(cache$entry) == 3L)
  rd_save(x, path, "second")
  stopifnot(identical(idx("first"), idx("second")))
  attr(x@object, "extra")[[1]][17] <- as.raw(42L)
  ref$data[2] <- 99
  rd_save(x, path, "edited")
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "normal")
  y <- rd_read(path, "edited")
  stopifnot(
    identical(idx("edited"), idx("normal")),
    methods::validObject(y),
    identical(y@object[[1]], x@object[[1]]),
    identical(y@object[[2]], x@object[[2]]),
    identical(y@object[[3]], attr(y@object, "shared")),
    identical(y@object[[3]], y@object[[3]]$self),
    identical(y@object[[3]]$data, ref$data),
    rd_read(path, "first")@object[[3]]$data[2] == 3
  )
}

# S4 slots can accompany an atomic data part, even a scalar. The slot
# values must follow the data part in the stream on both misses and hits.
test_atomic_slots <- function(path, idx) {
  box <- methods::setClass(
    "rdstoreTestBox", contains = "numeric",
    slots = c(weights = "integer", mask = "raw")
  )
  on.exit(methods::removeClass("rdstoreTestBox"))
  x <- box(rep(2, 2^17 + 1L), weights = rep(1L, 2^18), mask = raw(2^20))
  before <- serialize(x, NULL, version = 3)
  rd_save(x, path, "cold")
  stopifnot(identical(serialize(x, NULL, version = 3), before))
  first <- cache$entry
  x@mask[37] <- as.raw(42)
  rd_save(x, path, "warm")
  if (has_native) {
    stopifnot(length(first) == 3L, length(cache$entry) == 3L)
    same_block(first[[1]][[1]][[1]], cache$entry[[1]][[1]][[1]])
  }
  options(rdstore.reuse = FALSE)
  rd_save(x, path, "normal")
  restored <- rd_read(path, "warm")
  stopifnot(
    identical(idx("normal"), idx("warm")),
    identical(serialize(rd_read(path, "cold"), NULL, version = 3), before),
    methods::validObject(restored), identical(restored, x)
  )
  options(rdstore.reuse = TRUE)
  tiny <- box(1, weights = x@weights, mask = x@mask)
  rd_save(tiny, path, "scalar")
  if (has_native) stopifnot(length(cache$entry) == 2L)
  stopifnot(identical(rd_read(path, "scalar"), tiny))
}

with_store(test_types)
with_store(test_containers)
with_store(test_atomic_slots)
with_store(test_session)
with_store(test_repeated)
with_store(test_eligibility)
with_store(test_nested)
with_store(test_edits)
with_store(test_limits)
if (has_native) with_store(test_publication)
if (requireNamespace("data.table", quietly = TRUE)) {
  with_store(test_reference_updates)
}
