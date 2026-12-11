# Verify fastclime C implementation matches CVXR ground truth (setup.R).
# Tolerances: Frobenius relative error < 0.15, correlation > 0.95.

test_that("fastclime matches CVXR ground truth", {
  skip_if_not_installed("CVXR")

  withr::local_seed(27935248)
  n_obs <- 100L
  n_dim <- 10L
  rho <- 0.5

  idx <- seq_len(n_dim)
  Sigma_true <- rho^abs(outer(idx, idx, "-"))
  X <- mvrnorm(n_obs, mu = rep(0, n_dim), Sigma = Sigma_true)
  # Use identical centered ML covariance in both CVXR and fastclime.
  Sigma <- cov(X) * (1 - 1 / n_obs)

  cvxr_obj <- CLIME_CVXR(X = X, Sigma = Sigma, lambda = 0.1, solver = "SCS")
  fastclime_obj <- suppressMessages(
    fastclime(Sigma, lambda.min = 0.05, nlambda = 50)
  )
  fastclime_selector_obj <- fastclime.selector(
    fastclime_obj$lambdamtx,
    fastclime_obj$icovlist,
    lambda = 0.1
  )

  Omega_cvxr <- cvxr_obj$Omega
  Omega_fastclime <- fastclime_selector_obj$icov

  frob_error <- sqrt(sum((Omega_cvxr - Omega_fastclime)^2)) /
    sqrt(sum(Omega_cvxr^2))
  correlation <- cor(c(Omega_cvxr), c(Omega_fastclime))

  expect_lt(frob_error, 0.15)
  expect_gt(correlation, 0.95)
})
