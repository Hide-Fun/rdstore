library(rdstore)

# Use a binary connection to get the uncompressed version 3 stream, including
# for the missing-argument symbol, which cannot be rebound as a local value.
rds_bytes <- function(x) {
  con <- rawConnection(raw(), "wb")
  on.exit(close(con))
  saveRDS(x, con, version = 3)
  rawConnectionValue(con)
}

read_reference <- function(bytes) {
  con <- rawConnection(bytes, "rb")
  on.exit(close(con))
  readRDS(con)
}

snapshot_bytes <- function(path, ids) {
  blocks <- lapply(ids, function(id) {
    file <- file.path(path, "blocks", id)
    memDecompress(readBin(file, "raw", file.size(file)), "zstd")
  })
  do.call(c, blocks)
}

# Compare observable relationships inside each restored graph. Separate
# deserializations necessarily create distinct user environments.
reference_graph <- function() {
  e <- new.env(parent = baseenv(), hash = FALSE)
  e$self <- e
  e$n <- 20L
  delayedAssign("later", n + 1L, eval.env = e, assign.env = e)
  makeActiveBinding("twice", eval(quote(function() n * 2L), e), e)
  lockEnvironment(e, bindings = TRUE)
  list(
    env = e, alias = e, child = new.env(parent = e),
    add = eval(quote(function(x) x + n), e),
    formula = stats::as.formula("y ~ n", env = e)
  )
}

inspect_graph <- function(x) {
  e <- x$env
  stopifnot(
    identical(e, x$alias), identical(e, e$self),
    identical(e, parent.env(x$child)), identical(e, environment(x$add)),
    identical(e, environment(x$formula)), identical(parent.env(e), baseenv()),
    environmentIsLocked(e), bindingIsLocked("n", e), bindingIsActive("twice", e),
    identical(substitute(later, e), quote(n + 1L))
  )
  list(e$later, e$twice, x$add(3L))
}

inspect_source <- function(x) {
  src <- attr(x, "srcfile")
  refs <- attr(x, "srcref")
  for (ref in refs) {
    stopifnot(identical(attr(ref, "srcfile"), src))
  }
  attributes(x) <- NULL
  list(x, getSrcLines(src, 1L, 2L), lapply(refs, as.integer))
}

check_rds <- function(path, id, x, modes, inspect = identity) {
  bytes <- rds_bytes(x)
  # Keep the result in a list so a missing argument can be compared too.
  expected <- list(inspect(read_reference(bytes)))
  native <- setdiff(unique(modes$writer), "auto")
  for (i in seq_len(nrow(modes))) {
    mode <- modes[i, ]
    options(
      rdstore.writer = mode$writer, rdstore.threads = mode$threads,
      rdstore.reuse = mode$policy %in% c("cold", "warm")
    )
    key <- paste(id, mode$writer, mode$policy, sep = "-")
    rd_save(x, path, key, list(copy = identity))
    index <- readRDS(file.path(path, "snapshots", paste0(key, ".rds")))
    readers <- if (mode$threads == 0L) c("auto", native) else native
    for (view in list(NULL, "copy")) {
      full <- is.null(view)
      label <- paste(key, if (full) "full" else "view")
      ids <- if (full) index$full else index$views[[view]]
      if (!identical(bytes, snapshot_bytes(path, ids))) {
        stop("saveRDS stream mismatch for ", label)
      }
      for (reader in readers) {
        threads <- mode$threads
        # Both native readers must accept snapshots written by the R codec.
        if (reader != "auto" && threads == 0L) threads <- 4L
        options(rdstore.reader = reader, rdstore.threads = threads)
        actual <- list(inspect(rd_read(path, key, view)))
        if (!identical(
          actual, expected, num.eq = FALSE, single.NA = FALSE,
          attrib.as.set = FALSE, ignore.bytecode = FALSE
        )) {
          stop("readRDS mismatch for ", label, " with reader ", reader)
        }
      }
    }
  }
}

test_rds <- function() {
  old <- options(
    rdstore.threads = 4L, rdstore.reuse = FALSE,
    rdstore.reader = "auto", rdstore.writer = "auto"
  )
  path <- tempfile()
  on.exit({
    options(old)
    unlink(path, recursive = TRUE)
  })
  # Test each installed writer and reader independently of the defaults.
  native <- character()
  if (.Call(getFromNamespace("native_available", "rdstore"))) native <- "c"
  if (.Call(getFromNamespace("rust_available", "rdstore"))) native <- c(native, "rust")
  modes <- data.frame(writer = "auto", policy = "callback", threads = 0L)
  for (writer in native) {
    modes <- rbind(modes, data.frame(
      writer, policy = c("serial", "parallel", "cold", "warm"),
      threads = c(1L, 4L, 4L, 4L)
    ))
  }

  tagged <- rawToChar(as.raw(0xff))
  Encoding(tagged) <- "bytes"
  latin <- rawToChar(as.raw(0xe9))
  Encoding(latin) <- "latin1"
  labels <- rep(c(NA_character_, "", "NA", "\u83cc", "\u00e9", latin, tagged), 2^14)
  labels[4095:4098] <- strrep("x", c(32767L, 32768L, 32769L, 2^20 + 1L))
  cases <- list(
    null = NULL,
    empty = list(
      logical(), integer(), numeric(), complex(), raw(), character(),
      list(), expression(), matrix(numeric(), 0, 3)
    ),
    logical = c(TRUE, FALSE, NA),
    integer = c(-.Machine$integer.max, 0L, .Machine$integer.max, NA_integer_),
    double = c(-0, 0, Inf, -Inf, NA_real_, NaN, .Machine$double.xmin),
    complex = c(1 + 2i, NA_complex_, complex(real = NaN, imaginary = -0)),
    raw = as.raw(0:255),
    strings = c("", NA_character_, "\u83cc", tagged, strrep("x", 32769)),
    character_array = structure(
      labels, dim = c(2^14, 7L), class = "labels", unit = "text"
    ),
    character_frame = data.frame(
      group = rep(c("treatment", "control"), 2^15),
      id = sprintf("id%08d", seq_len(2^16))
    ),
    array = array(
      1:8, c(2, 2, 2), dimnames = list(a = NULL, b = c("x", "y"), c = NULL)
    ),
    attributes = structure(
      list(a = 1, a = NULL), class = c("custom", "list"),
      units = "m", metadata = list(value = NA)
    ),
    frame = data.frame(
      group = ordered(c("b", NA, "a")), day = as.Date("2020-01-01"),
      time = as.POSIXct("2020-01-01", tz = "UTC"), items = I(list(1, 2:3, NULL))
    ),
    series = stats::ts(1:24, start = c(2000, 3), frequency = 12),
    model = stats::lm(
      stats::as.formula("mpg ~ wt", env = globalenv()), data = mtcars
    ),
    s4 = methods::new("classPrototypeDef", object = list(a = 1L)),
    s4_list = methods::new("namedList", list(a = 1L)),
    altrep = list(1:1000000, as.double(100000:1), as.character(1:1000)),
    symbol = quote(unbound_name),
    call = quote(a[, , drop = FALSE]),
    expression = expression(a + 1, stop("do not evaluate")),
    pairlist = formals(function(x, y = x, ...) NULL),
    builtin = sum,
    special = `if`,
    compiled = compiler::cmpfun(eval(quote(function(x) x + 1L), baseenv())),
    environments = list(emptyenv(), baseenv(), globalenv(), asNamespace("stats")),
    pointer = getFromNamespace("native_available", "rdstore")$address,
    mixed = list(
      raw(32725), rep(c(0L, NA_integer_), 2^17),
      rep(c(NA_real_, -0, NaN, Inf), 2^15 + 1L), raw(1048577)
    ),
    wrapped = list(
      setNames(rep(1, 2^17), rep("x", 2^17)),
      structure(seq_len(2^18), unit = "m"),
      sort(rep(c(2, 1), 2^16))
    ),
    slots = methods::new("classPrototypeDef", object = structure(
      list(
        factor(rep(1:2, 2^17)),
        as.expression(list(rep(c(TRUE, NA), 2^17)))
      ),
      extra = rep(c(1i, 2 + 0i, NA_complex_), length.out = 2^16 + 1L)
    )),
    missing = quote(expr = )
  )
  for (id in names(cases)) {
    check_rds(path, id, cases[[id]], modes)
  }
  check_rds(path, "graph", reference_graph(), modes, inspect_graph)
  code <- parse(text = c("1 + 2", "foo[1, ]"), keep.source = TRUE)
  check_rds(path, "source", code, modes, inspect_source)

  # Compare serialized handles only. Never use a restored connection.
  con <- rawConnection(as.raw(1:5))
  on.exit(close(con), add = TRUE)
  check_rds(path, "connection", con, modes)

  if (requireNamespace("data.table", quietly = TRUE)) {
    tab <- data.table::data.table(x = rep(1L, 2^18))
    check_rds(path, "datatable", tab, modes)
  }
  if (requireNamespace("Matrix", quietly = TRUE)) {
    counts <- matrix(rep(c(1L, 0L), 2^17), nrow = 1024)
    sparse <- Matrix::Matrix(counts, sparse = TRUE)
    check_rds(path, "sparse", sparse, modes)
    if (requireNamespace("SummarizedExperiment", quietly = TRUE)) {
      se <- SummarizedExperiment::SummarizedExperiment(
        assays = list(dense = counts, sparse = sparse)
      )
      check_rds(path, "experiment", se, modes)
    }
  }
}

test_rds()
