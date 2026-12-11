# fastclime.selector(): Solution path selector for a given lambda
# Authors: Haotian Pang, Han Liu and Robert Vanderbei
# Emails: <hpang@princeton.edu>, <hanliu@princeton.edu> and <rvdb@princeton.edu>
# Date: April 22nd 2016
# Version: 1.4.1

#' @title Select Solution Path for Given Lambda
#' @description Selects the appropriate solution from the computed path for a
#'   given lambda value.
#' @param lambdamtx A \code{maxnlambda} by \code{d} matrix of regularization
#'   parameters returned by \code{\link{fastclime}}.
#' @param icovlist A list of \code{d} by \code{d} precision matrices returned by
#'   \code{\link{fastclime}}.
#' @param lambda Target regularization parameter.
#' @param adaj Logical flag indicating whether to construct the sparse adjacency
#'   matrix \code{adaj} and compute \code{sparsity}. Defaults to \code{TRUE}.
#'   Set to \code{FALSE} to skip sparse matrix construction (returning
#'   \code{adaj = NULL} and \code{sparsity = NULL}).
#' @export
fastclime.selector <- function(lambdamtx, icovlist, lambda, adaj = TRUE) {
  if (!is.logical(adaj) || length(adaj) != 1L || is.na(adaj)) {
    stop("adaj must be a single logical value (TRUE or FALSE)")
  }

  n_dim <- ncol(icovlist[[1L]])
  # Keep matrix shape when lambdamtx has a single row.
  lambda_mat <- as.matrix(lambdamtx)
  maxnlambda <- nrow(lambda_mat)
  icov <- matrix(0, n_dim, n_dim)
  threshold <- 1e-5

  seq_idx <- colSums(lambda_mat > lambda)
  step_idx <- pmin(seq_idx + 1L, maxnlambda)

  for (col_idx in seq_len(n_dim)) {
    icov[, col_idx] <- icovlist[[step_idx[col_idx]]][, col_idx]
  }

  # Element-wise min-magnitude symmetrization; break exact-magnitude ties
  # deterministically via upper-triangle precedence so icov is always symmetric.
  t_icov <- t(icov)
  abs_icov <- abs(icov)
  abs_t_icov <- abs(t_icov)
  idx <- abs_icov > abs_t_icov | (abs_icov == abs_t_icov & lower.tri(icov))
  icov[idx] <- t_icov[idx]

  if (adaj) {
    icov_offdiag <- icov
    diag(icov_offdiag) <- 0
    adaj_mat <- Matrix(abs(icov_offdiag) > threshold, sparse = TRUE) * 1
    sparsity <- sum(adaj_mat) / (n_dim^2 - n_dim)
  } else {
    adaj_mat <- NULL
    sparsity <- NULL
  }

  if (any(seq_idx >= maxnlambda)) {
    warning(
      paste0(
        "Some columns do not reach the required lambda!\n",
        "You may want to increase lambda.min or use a larger nlambda."
      )
    )
  }

  result <- list("icov" = icov, "adaj" = adaj_mat, "sparsity" = sparsity)
  class(result) <- "fastclime.selector"

  return(result)
}
