# Keep R's normal library layout and its full compiled-code checks.
install_files <- function(files, subdir) {
  dest <- file.path(R_PACKAGE_DIR, paste0(subdir, R_ARCH))
  dir.create(dest, recursive = TRUE, showWarnings = FALSE)
  if (!all(file.copy(files, dest, overwrite = TRUE, copy.mode = TRUE))) {
    stop("Cannot install rdstore files in ", dest)
  }
}

libs <- paste0(R_PACKAGE_NAME, SHLIB_EXT)
if (file.exists("symbols.rds")) libs <- c(libs, "symbols.rds")
install_files(libs, "libs")
if (file.exists("rdstore-worker")) install_files("rdstore-worker", "bin")
