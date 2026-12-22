library(rdstore)

# Rscript --vanilla inst/compare.R [repetitions] [rdstore.threads]
elapsed_ms <- function(expr) {
  start <- as.numeric(Sys.time())
  force(expr)
  1000 * (as.numeric(Sys.time()) - start)
}

trial <- function(fit, changed, views) {
  store <- tempfile()
  file <- tempfile()
  on.exit(unlink(c(store, file), recursive = TRUE))

  gc()
  rds_write <- elapsed_ms(saveRDS(fit, file, compress = "zstd"))
  rds_read <- elapsed_ms(x <- readRDS(file))
  rds_beta <- rds_read + elapsed_ms(beta <- coef(x))
  stopifnot(identical(x, fit))
  rm(x)

  gc()
  write <- elapsed_ms(first <- rd_save(fit, store, "a", views))
  read <- elapsed_ms(y <- rd_read(store, "a"))
  stopifnot(identical(y, fit))
  rm(y)
  delta <- elapsed_ms(second <- rd_save(changed, store, "b", views))
  reuse <- elapsed_ms(third <- rd_save(fit, store, "c", views))
  partial <- elapsed_ms(for (i in seq_len(20)) {
    z <- rd_read(store, "a", "beta")
  }) / 20
  stopifnot(
    identical(z, beta),
    identical(rd_read(store, "b"), changed),
    third$new_blocks == 0
  )
  result <- data.frame(
    method = c("RDS zstd", "rdstore", "rdstore delta", "rdstore unchanged"),
    write_ms = c(rds_write, write, delta, reuse),
    full_read_ms = c(rds_read, read, NA, NA),
    beta_ms = c(rds_beta, partial, NA, NA),
    bytes = c(file.size(file), first$added_bytes, second$added_bytes, third$added_bytes)
  )
  list(times = result, info = rd_info(store, "a"))
}

compare <- function(fit, args) {
  runs <- if (length(args)) as.numeric(args[[1]]) else 1L
  stopifnot(is.finite(runs), runs >= 1, runs == floor(runs))
  if (length(args) >= 2L) {
    old <- options(rdstore.threads = as.numeric(args[[2]]))
    on.exit(options(old))
  }
  views <- list(beta = coef, vcov = vcov)
  warm <- tempfile()
  on.exit(unlink(warm, recursive = TRUE), add = TRUE)
  rd_save(fit, warm, "warm", views)
  rd_read(warm, "warm")
  rd_read(warm, "warm", "beta")

  set.seed(42)
  fit$draws <- matrix(rnorm(2^21), ncol = 8)
  changed <- fit
  changed$draws[500000] <- 1
  results <- lapply(seq_len(runs), function(i) trial(fit, changed, views))
  print(results[[1]]$info)
  summary <- results[[1]]$times
  for (column in names(summary)[-1]) {
    values <- vapply(results, function(x) x$times[[column]], numeric(nrow(summary)))
    summary[[column]] <- apply(values, 1, median)
  }
  backend <- get0("codec_threads", asNamespace("rdstore"), inherits = FALSE)
  workers <- if (is.null(backend)) 0L else backend()
  cat("Block backend:", if (workers) paste("native,", workers) else "R", "\n")
  cat("Median of", runs, "trial(s). Times in milliseconds.\n")
  print(summary, row.names = FALSE)
}

compare(lm(mpg ~ wt + cyl, data = mtcars), commandArgs(trailingOnly = TRUE))
