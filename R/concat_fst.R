#' Concatenate fst files row-wise without recompression
#'
#' Writes one ordinary fst file (format 1, readable by every fst version) with the rows of
#' \code{paths} in the given order. The compressed column blocks are copied as they are, so
#' the cost is about that of copying the files.
#'
#' Requirements, all checked: the inputs are ordinary fst files (written by
#' \code{write_fst()}, not extended by \code{append_rows_fst()} or
#' \code{append_columns_fst()}), have no keys, have the same column names, types and
#' attributes, identical factor levels, and were written with the same kind of compression
#' (\code{compress > 0} for all, or 0 for all). Supported column types are integer, double,
#' integer64 and factor. Every input except the last one with rows must have a row count
#' that is a multiple of 4096 (the block size of integer and factor columns; double columns
#' use 2048), so that the block grids line up. Inputs with zero rows are skipped.
#'
#' @param paths character, the fst files in output order.
#' @param path character, the output file (overwritten). It must not be one of \code{paths}.
#' @return invisible number of rows written.
#' @export
#' @examples
#' f <- tempfile(fileext = c(".fst", ".fst", ".fst"))
#' write_fst(data.frame(x = 1:4096, y = factor(rep(c("a", "b"), 2048))), f[1])
#' write_fst(data.frame(x = 1:10, y = factor(rep(c("a", "b"), 5))), f[2])
#' concat_fst(f[1:2], f[3])
#' nrow(read_fst(f[3]))
concat_fst <- function(paths, path) {
  if (!is.character(paths) || !length(paths) || anyNA(paths)) stop("Please specify the input files as a character vector.")
  if (!is.character(path) || length(path) != 1L || is.na(path) || !nzchar(path)) stop("Please specify a single output path.")
  paths <- normalizePath(paths, mustWork = TRUE)
  out <- normalizePath(path, mustWork = FALSE)
  if (out %in% paths) stop("The output path must differ from the input paths.")
  invisible(fstconcat(paths, out))
}
