library(rdstore)

# Rscript --vanilla inst/compare-small.R [trials]
compare_small <- function(x, runs) {
  root <- tempfile()
  on.exit(unlink(root, recursive = TRUE, expand = FALSE))
  store <- file.path(root, "existing")
  rd_save(x, store, "seed")

  measure_ms <- function(expr) {
    start <- as.numeric(Sys.time())
    force(expr)
    1000 * (as.numeric(Sys.time()) - start)
  }

  small_trial <- function(i) {
    # All four writes use the same object. Each trial introduces a new key.
    y <- x
    if (is.data.frame(y)) {
      y[1, 1] <- -i
    } else {
      y[1] <- -i
    }
    file <- file.path(root, paste0(i, ".rds"))
    fresh <- file.path(root, paste0("new", i))
    edit <- paste0("edit", i)
    same <- paste0("same", i)
    order <- c("rds", "new", "existing")
    if (i %% 2L == 0L) order <- rev(order)
    for (method in order) {
      if (method == "rds") {
        rds <- measure_ms(saveRDS(y, file))
      } else if (method == "new") {
        new <- measure_ms(first <- rd_save(y, fresh, "first"))
      } else {
        changed <- measure_ms(delta <- rd_save(y, store, edit))
        unchanged <- measure_ms(hit <- rd_save(y, store, same))
      }
    }
    stopifnot(
      first$new_blocks == 1, delta$new_blocks == 1, hit$new_blocks == 0,
      identical(readRDS(file), y), identical(rd_read(fresh, "first"), y),
      identical(rd_read(store, edit), y), identical(rd_read(store, same), y)
    )
    c(saveRDS = rds, new_store = new, changed = changed, unchanged = unchanged)
  }

  small_trial(0L)
  times <- vapply(seq_len(runs), small_trial, numeric(4L))
  apply(times, 1, median)
}

local({
  args <- commandArgs(trailingOnly = TRUE)
  runs <- if (length(args)) as.numeric(args[[1]]) else 51L
  stopifnot(is.finite(runs), runs >= 1, runs == floor(runs))
  set.seed(42)
  inputs <- list(integer = 1L, mtcars = mtcars, doubles = rnorm(2048L))
  results <- vapply(inputs, compare_small, numeric(4L), runs = runs)
  cat("Median elapsed milliseconds over", runs, "trials per input\n")
  print(round(t(results), 3))
})
