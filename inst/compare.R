library(rdstore)
compare <- function(fit) {
    set.seed(42)
    fit$draws <- matrix(rnorm(2^21), ncol = 8)
    s <- tempfile()
    f <- tempfile()
    on.exit(unlink(c(s, f), recursive = TRUE))
    v <- list(beta = coef, vcov = vcov)
    elapsed <- function(expr) unname(system.time(force(expr), gcFirst = FALSE)["elapsed"])
    w <- elapsed(saveRDS(fit, f, compress = "zstd"))
    a <- elapsed(first <- rd_save(fit, s, "a", v))
    r <- elapsed(x <- readRDS(f))
    b <- elapsed(y <- rd_read(s, "a"))
    p <- elapsed(z <- rd_read(s, "a", "beta"))
    stopifnot(identical(x, y), identical(z, coef(x)))
    fit$draws[500000] <- 1
    d <- elapsed(second <- rd_save(fit, s, "b", v))
    print(rd_info(s, "a"))
    print(data.frame(method = c("RDS zstd", "rdstore", "rdstore delta"),
                     write_s = c(w, a, d), full_read_s = c(r, b, NA),
                     beta_s = c(r, p, NA),
                     bytes = c(file.size(f), first$added_bytes, second$added_bytes)))
}
model <- lm(mpg ~ wt + cyl, data = mtcars)
compare(model)
