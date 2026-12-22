# rdstore

Apply these project guidelines alongside the global instructions.

## Language

- Use Japanese by default for conversations and progress reports with the user.
- Use English by default for material that may become public on GitHub. This includes commit subjects and bodies, branch names, issues, pull requests, reviews, discussions, and release notes.
- Write repository content in English by default, including documentation, code comments, and user-facing messages.

## R development

- Follow the [Tidyverse style guide](https://style.tidyverse.org/) when writing R code.
- Consult [R Packages (2e)](https://r-pkgs.org/) for package structure, development workflows, documentation, testing, and checks. Refer to [Writing R Extensions](https://cran.r-project.org/doc/manuals/r-release/R-exts.html) for official R requirements and native interfaces.
- Keep exports, help pages, README examples, and tests in sync with public API changes.
- After implementation changes, install the working source into a temporary library and run `tests/roundtrip.R` against that installation.

## Git and GitHub

- Treat all tracked files and commit history as potentially public. Keep private experiments out of the publication branch and its history. Review the full history intended for publication before making a repository public.
- Obtain explicit user approval for visibility changes, pushes, tags and releases. Before pushing, verify that the destination, branch and current visibility match the approved scope.
- Keep research data, saved models, local stores, credentials, and build artifacts out of Git. Use reproducible synthetic data or datasets bundled with R for tests.
