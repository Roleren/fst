context("concat_fst")

concat_table <- function(n, lv = c("1", "10", "2", "X"), seed = n) {
  set.seed(seed)
  data.frame(seqnames = factor(sample(lv, n, TRUE), levels = lv), start = sample.int(1e8, n, TRUE),
             size = sample(c(NA, 20:35), n, TRUE),
             score = if (n %% 2) runif(n) * 1e3 else as.numeric(sample(1e4, n, TRUE)))
}

test_that("concat_fst equals rbind for block-aligned inputs and any compression", {
  for (comp in c(0, 50, 100)) {
    ns <- c(4096 * 3, 0, 4096 * 7, 1234)
    tabs <- lapply(ns, concat_table)
    f <- tempfile(fileext = rep(".fst", length(ns)))
    for (i in seq_along(ns)) write_fst(tabs[[i]], f[i], compress = comp)
    out <- tempfile(fileext = ".fst")
    expect_equal(concat_fst(f, out), sum(ns))
    ref <- do.call(rbind, tabs); rownames(ref) <- NULL
    expect_equal(read_fst(out), ref)
    expect_equal(read_fst(out, from = 4000, to = 20000), ref[4000:20000, ], check.attributes = FALSE)
    expect_equal(metadata_fst(out)$nrOfRows, sum(ns))
  }
})

test_that("concat_fst refuses unaligned, mismatching, keyed and appended inputs", {
  f <- tempfile(fileext = c(".fst", ".fst")); out <- tempfile(fileext = ".fst")
  write_fst(concat_table(100), f[1]); write_fst(concat_table(10), f[2])
  expect_error(concat_fst(f, out), "not a multiple of the block size")
  write_fst(concat_table(4096), f[1]); write_fst(concat_table(10, lv = c("1", "2")), f[2])
  expect_error(concat_fst(f, out), "different levels")
  write_fst(concat_table(10)[, -3], f[2])
  expect_error(concat_fst(f, out), "different number of columns")
  x <- data.table::as.data.table(concat_table(4096)); data.table::setkey(x, start); write_fst(x, f[1])
  expect_error(concat_fst(f, out), "key columns")
  write_fst(concat_table(4096), f[1]); append_rows_fst(concat_table(5), f[1])
  expect_error(concat_fst(f, out), "format 1")
  expect_error(concat_fst(f[1], f[1]), "must differ")
})
