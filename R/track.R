# Private opt-in for the assignment experiment. Do not change existing
# matrices or attach a class automatically on restore.
track_matrix <- function(x) {
  ns <- environment(track_matrix)
  wrap <- get0("rd_array", envir = ns, inherits = FALSE)
  if (is.null(wrap)) stop("The private ALTREP experiment is disabled")
  if (!is.matrix(x) || !is.double(x) || is.object(x) ||
      !identical(names(attributes(x)), "dim")) {
    stop("Tracking requires an ordinary double matrix with dimensions only")
  }
  if (is.null(session_cache$plain) &&
      !is.null(utils::getS3method("[<-", "rdstore_matrix", optional = TRUE))) {
    stop("A replacement method for rdstore_matrix is already registered")
  }
  y <- .Call(wrap, x)
  if (is.null(session_cache$plain)) {
    registerS3method("[<-", "rdstore_matrix", replace_tracked, envir = ns)
    session_cache$plain <- get("rd_plain", envir = ns, inherits = FALSE)
    session_cache$is_editor <- get("rd_is_editor", envir = ns, inherits = FALSE)
    session_cache$setter <- get("rd_replace", envir = ns, inherits = FALSE)
  }
  tag <- .Call(get("rd_editor_tag", envir = ns, inherits = FALSE))
  class(y) <- structure(c("rdstore_matrix", "matrix", "array"), .rdstore_editor = tag)
  y
}

scalar_index <- function(i, limit) {
  (is.integer(i) || is.double(i)) && !is.object(i) && is.null(dim(i)) &&
    length(i) == 1L && is.finite(i) && i >= 1 && i <= limit && i == trunc(i)
}

replace_tracked <- function(x, ..., value) {
  if (!.Call(session_cache$is_editor, x)) {
    return(NextMethod())
  }
  # Keep subscripts positional even when named, as base matrices do.
  # The number of dots distinguishes x[i] from x[i,]. Only handle scalar
  # edits that preserve the double type and the current dimensions.
  n <- ...length()
  if (n > 0L && !missing(..1) && !is.object(value) && length(value) == 1L &&
      typeof(value) %in% c("double", "integer", "logical") &&
      is.null(dim(value)) && is.matrix(x)) {
    at <- NULL
    if (n == 1L && scalar_index(..1, length(x))) {
      at <- ..1
    } else if (n == 2L && !missing(..2) && scalar_index(..1, nrow(x)) &&
               scalar_index(..2, ncol(x))) {
      at <- ..1 + (..2 - 1) * nrow(x)
    }
    if (!is.null(at)) {
      out <- .Call(session_cache$setter, x, as.integer(at), as.double(value))
      if (!is.null(out)) return(out)
    }
  }
  # Let the primitive handle recycling, missing indices and coercion.
  out <- NextMethod()
  if (inherits(out, "rdstore_matrix")) class(out) <- NULL
  out
}
