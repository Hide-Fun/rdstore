key <- function(x) digest::digest(x, algo = "blake3", serialize = FALSE)

codec_threads <- function() {
  if (!.Call(native_available)) {
    return(0L)
  }
  n <- getOption("rdstore.threads", 4L)
  if (!is.numeric(n) || length(n) != 1L || !n %in% 0:8) {
    stop("rdstore.threads must be an integer from 0 to 8")
  }
  as.integer(n)
}

index_path <- function(store, id) {
    stopifnot(is.character(store), length(store) == 1L, !is.na(store), nzchar(store),
              is.character(id), length(id) == 1L, !is.na(id),
              grepl("^[a-zA-Z0-9][a-zA-Z0-9_.-]{0,99}$", id))
    file.path(store, "snapshots", paste0(id, ".rds"))
}

# A hard link publishes a complete file without replacing another writer's file.
publish <- function(path, bytes, shared = FALSE) {
    tmp <- tempfile(tmpdir = dirname(path))
    on.exit(unlink(tmp))
    writeBin(bytes, tmp)
    if (file.size(tmp) != length(bytes)) stop("Incomplete write")
    if (!suppressWarnings(file.link(tmp, path))) {
        if (!shared || !file.exists(path)) stop("Cannot publish ", path)
        return(FALSE)
    }
    TRUE
}

session_cache <- new.env(parent = emptyenv())

ensure_directory <- function(path) {
  if (!dir.exists(path) && !dir.create(path, recursive = TRUE) && !dir.exists(path)) {
    stop("Cannot create ", path)
  }
}

# Old stores have a snapshots directory but no boundary marker. Publish
# the marker before creating that directory when initializing a new store.
prepare_store <- function(store) {
  mode <- getOption("rdstore.chunking", "auto")
  if (!is.character(mode) || length(mode) != 1L ||
      !mode %in% c("auto", "fixed", "content")) {
    stop("rdstore.chunking must be 'auto', 'fixed' or 'content'")
  }
  marker <- file.path(store, ".rdstore-content-v1")
  snapshots <- file.path(store, "snapshots")
  ensure_directory(file.path(store, "blocks"))
  if (!dir.exists(snapshots) && mode != "fixed" && !file.exists(marker)) {
    publish(marker, raw(), shared = TRUE)
  }
  ensure_directory(snapshots)
  if (mode == "auto") file.exists(marker) else mode == "content"
}

rd_save <- function(x, store, id, views = list()) {
    path <- index_path(store, id)
    if (file.exists(path)) stop("Snapshot already exists")
    stopifnot(is.list(views))
    if (length(views)) {
        nm <- names(views)
        stopifnot(!is.null(nm), !anyNA(nm), all(nzchar(nm)), !anyDuplicated(nm),
                  all(vapply(views, is.function, logical(1))))
    }
    threads <- codec_threads()
    force(x)
    values <- lapply(views, function(f) f(x))
    blocks <- file.path(store, "blocks")
    content <- prepare_store(store)
    added <- reused <- count <- 0
    reuse <- threads > 0L && isTRUE(getOption("rdstore.reuse", FALSE))
    entry <- if (reuse) session_cache$entry
    if (reuse && is.null(entry)) entry <- list()
    encode <- function(object, cache = NULL) {
        if (threads > 0L) {
            result <- .Call(stream_write, object, path.expand(blocks), threads, cache, content)
            if (!is.null(cache)) entry <<- result$cache
            count <<- count + result$new_blocks
            added <<- added + result$added_bytes
            reused <<- reused + result$reused_raw_bytes
            return(result$ids)
        }
        ids <- character(64L)
        i <- 0L
        # Metadata and vector blocks often alternate. Keep just one of each.
        recent <- list(NULL, NULL)
        hashes <- character(2L)
        emit <- function(b) {
            slot <- 1L + (length(b) >= 32768L)
            if (identical(recent[[slot]], b)) {
                h <- hashes[[slot]]
            } else {
                h <- key(b)
                recent[[slot]] <<- b
                hashes[[slot]] <<- h
            }
            i <<- i + 1L
            if (i > length(ids)) length(ids) <<- 2L * length(ids)
            ids[i] <<- h
            dest <- file.path(blocks, h)
            if (!file.exists(dest)) {
                z <- memCompress(b, "zstd")
                if (publish(dest, z, TRUE)) {
                    added <<- added + length(z)
                    count <<- count + 1
                    return(invisible(NULL))
                }
            }
            reused <<- reused + length(b)
            invisible(NULL)
        }
        .Call(stream_write, object, emit, threads, NULL, content)
        ids[seq_len(i)]
    }
    idx <- list(version = 1L, full = encode(x, entry), views = lapply(values, encode))
    meta <- serialize(idx, NULL, version = 3)
    publish(path, meta)
    session_cache$entry <- entry
    invisible(list(new_blocks = count, added_bytes = added + length(meta),
                   reused_raw_bytes = reused))
}

index <- function(store, id) {
    idx <- readRDS(index_path(store, id))
    if (!identical(idx$version, 1L)) stop("Unknown format")
    idx
}

rd_info <- function(store, id) {
    idx <- index(store, id)
    sizes <- function(h) sum(file.size(file.path(store, "blocks", unique(h))))
    list(full_bytes = sizes(idx$full), view_bytes = vapply(idx$views, sizes, numeric(1)))
}

rd_read <- function(store, id, view = NULL) {
    idx <- index(store, id)
    ids <- idx$full
    if (!is.null(view)) {
        stopifnot(is.character(view), length(view) == 1L, view %in% names(idx$views))
        ids <- idx$views[[view]]
    }
    stopifnot(length(ids) > 0L, all(grepl("^[0-9a-f]{64}$", ids)))
    threads <- codec_threads()
    if (threads > 0L) {
        blocks <- path.expand(file.path(store, "blocks"))
        return(.Call(stream_read, blocks, ids, threads))
    }
    i <- 0L
    # Only retain verified bytes for this read, never across snapshots.
    recent <- list(NULL, NULL)
    hashes <- character(2L)
    fetch <- function() {
        i <<- i + 1L
        h <- ids[[i]]
        if (h == hashes[[1L]]) return(recent[[1L]])
        if (h == hashes[[2L]]) return(recent[[2L]])
        path <- file.path(store, "blocks", h)
        n <- file.size(path)
        if (is.na(n) || n > 2^21) stop("Missing or oversized block ", h)
        b <- memDecompress(readBin(path, "raw", n), "zstd")
        if (!identical(key(b), h)) stop("Corrupt block ", h)
        slot <- 1L + (length(b) >= 32768L)
        recent[[slot]] <<- b
        hashes[[slot]] <<- h
        b
    }
    # A bare missing-argument symbol would make the local binding unreadable.
    result <- list(.Call(stream_read, fetch, ids, threads))
    if (i != length(ids)) stop("Trailing blocks")
    result[[1L]]
}
