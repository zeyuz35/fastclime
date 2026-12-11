#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _OPENMP
#include <omp.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#define FC_USE_PTHREADS 1
#endif

#define R_NO_REMAP
#include <R.h>
#include <Rinternals.h>

#include "solver_core.h"

typedef struct {
    int n_steps;
    int step_cap;
    double *mu;    /* length n_steps */
    int *step_off; /* length n_steps + 1 */
    int nnz;
    int nnz_cap;
    int *idx;    /* row indices 0..m0-1 */
    double *val; /* values with |val| > FC_EPS3 */
} fc_col_path_t;

typedef struct {
    int m0;
    int m;
    int n;
    int N_val;
    int nz;
    int lambda_val;
    double lambdamin;
    int *ia;
    int *ka;
    double *a;
    int *iat;
    int *kat;
    double *at;
    double *c;
    fc_col_path_t *paths;
    volatile int oom_flag;
} fc_param_ctx_t;

typedef struct {
    fc_solver_state_t *state;
    double *b;
    double *output_vec;
} fc_col_work_t;

static void fc_col_path_free(fc_col_path_t *p) {
    FC_FREE(p->mu);
    FC_FREE(p->step_off);
    FC_FREE(p->idx);
    FC_FREE(p->val);
    p->n_steps = 0;
    p->step_cap = 0;
    p->nnz = 0;
    p->nnz_cap = 0;
}

static void fc_col_path_init(fc_col_path_t *p, int max_steps) {
    int init_steps = max_steps < 32 ? max_steps : 32;
    int init_nnz = init_steps * 8;

    p->n_steps = 0;
    p->step_cap = init_steps;
    p->nnz = 0;
    p->nnz_cap = init_nnz;

    p->mu = (double *)FC_MALLOC((size_t)init_steps, sizeof(double));
    p->step_off = (int *)FC_MALLOC((size_t)(init_steps + 1), sizeof(int));
    p->idx = (int *)FC_MALLOC((size_t)init_nnz, sizeof(int));
    p->val = (double *)FC_MALLOC((size_t)init_nnz, sizeof(double));
    p->step_off[0] = 0;
}

static void fc_col_path_grow_steps(fc_col_path_t *p, int max_steps) {
    int new_cap = p->step_cap <= max_steps / 2 ? p->step_cap * 2 : max_steps;
    p->mu = (double *)FC_REALLOC(p->mu, (size_t)new_cap, sizeof(double));
    p->step_off =
        (int *)FC_REALLOC(p->step_off, (size_t)(new_cap + 1), sizeof(int));
    p->step_cap = new_cap;
}

static void fc_col_path_push_nz(fc_col_path_t *p, int row, double val) {
    if (p->nnz >= p->nnz_cap) {
        if (p->nnz_cap > INT_MAX / 2) {
            fc_oom_fail("Path buffer overflow");
        }
        int new_cap = p->nnz_cap * 2;
        p->idx = (int *)FC_REALLOC(p->idx, (size_t)new_cap, sizeof(int));
        p->val = (double *)FC_REALLOC(p->val, (size_t)new_cap, sizeof(double));
        p->nnz_cap = new_cap;
    }
    p->idx[p->nnz] = row;
    p->val[p->nnz] = val;
    p->nnz++;
}

static void fc_col_work_cleanup(fc_col_work_t *w) {
    FC_FREE(w->output_vec);
    FC_FREE(w->b);
    if (w->state != NULL) {
        /* a/ia/ka and at/iat/kat are shared read-only across columns */
        w->state->a = NULL;
        w->state->ia = NULL;
        w->state->ka = NULL;
        w->state->at = NULL;
        w->state->iat = NULL;
        w->state->kat = NULL;
        fc_solver_state_destroy(w->state);
        w->state = NULL;
    }
}

static int solve_one_column(fc_param_ctx_t *ctx, int col_idx,
                            int use_oom_trap) {
    fc_col_work_t work;
    work.state = NULL;
    work.b = NULL;
    work.output_vec = NULL;

    fc_col_path_t *path = &ctx->paths[col_idx];
    jmp_buf oom_env;

    if (use_oom_trap) {
        if (setjmp(oom_env) != 0) {
            fc_oom_jmp_buf = NULL;
            fc_col_work_cleanup(&work);
            fc_col_path_free(path);
            return -1;
        }
        fc_oom_jmp_buf = &oom_env;
    }

    int m = ctx->m;
    int n = ctx->n;
    int m0 = ctx->m0;
    int N_val = ctx->N_val;
    int lambda_val = ctx->lambda_val;

    fc_col_path_init(path, lambda_val);

    work.b = (double *)FC_CALLOC((size_t)m, sizeof(double));
    work.b[col_idx] = 1.0;
    work.b[col_idx + m0] = -1.0;

    fc_solver_state_t *state =
        fc_solver_state_create_with_transpose(m, n, ctx->nz, 0);
    work.state = state;

    FC_FREE(state->dual_N_bar);
    state->dual_N_bar = NULL;

    state->a = ctx->a;
    state->ia = ctx->ia;
    state->ka = ctx->ka;
    state->at = ctx->at;
    state->iat = ctx->iat;
    state->kat = ctx->kat;

    for (int j = 0; j < n; j++) {
        state->nonbasics[j] = j;
        state->basicflag[j] = -j - 1;
        state->dual_N[j] = -ctx->c[j];
    }

    for (int i = 0; i < m; i++) {
        state->basics[i] = n + i;
        state->basicflag[n + i] = i;
        state->primal_B[i] = work.b[i];
        state->primal_B_bar[i] = 1.0;
    }

    fc_lufac(state->lu_ctx, m, state->ka, state->ia, state->a, state->basics,
             0);

    work.output_vec = (double *)FC_CALLOC((size_t)N_val, sizeof(double));
    double *output_vec = work.output_vec;

    for (int iter = 0; iter < lambda_val; iter++) {
        if (iter >= path->step_cap) {
            fc_col_path_grow_steps(path, lambda_val);
        }

        double mu;
        int col_out, col_in;

        fc_simplex_find_mu_primal_only(state, &mu, &col_out);

        path->mu[iter] = mu;

        memset(output_vec, 0, (size_t)N_val * sizeof(double));
        for (int i = 0; i < m; i++) {
            output_vec[state->basics[i]] =
                state->primal_B[i] + mu * state->primal_B_bar[i];
        }

        for (int i = 0; i < m0; i++) {
            double diff = output_vec[i] - output_vec[i + m0];
            if (fabs(diff) > FC_EPS3) {
                fc_col_path_push_nz(path, i, diff);
            }
        }

        path->n_steps = iter + 1;
        path->step_off[path->n_steps] = path->nnz;

        if (mu <= ctx->lambdamin) {
            break;
        }
        if (mu <= FC_EPS3) {
            break;
        }

        fc_simplex_compute_dy(state, col_out);

        col_in = fc_simplex_ratio_test(state->dual_dy, state->dual_idy,
                                       state->dual_ndy, state->dual_N,
                                       state->dual_N_bar, mu);

        if (col_in == -1) {
            break;
        }

        fc_simplex_compute_dx(state, col_in);
        fc_simplex_update_vars(state, col_in, col_out);
        fc_simplex_update_basis(state, col_in, col_out);
        fc_refactor(state->lu_ctx, m, state->ka, state->ia, state->a,
                    state->basics, col_out, 0);
    }

    fc_col_work_cleanup(&work);
    if (use_oom_trap) {
        fc_oom_jmp_buf = NULL;
    }
    return 0;
}

#ifdef FC_USE_PTHREADS
typedef struct {
    fc_param_ctx_t *ctx;
    int next_col;
    pthread_mutex_t lock;
} fc_pthread_pool_t;

static void *fc_pthread_worker(void *arg) {
    fc_pthread_pool_t *pool = (fc_pthread_pool_t *)arg;
    for (;;) {
        int col_idx;
        int aborted;

        pthread_mutex_lock(&pool->lock);
        aborted = pool->ctx->oom_flag;
        col_idx = pool->next_col;
        if (!aborted && col_idx < pool->ctx->m0) {
            pool->next_col++;
        }
        pthread_mutex_unlock(&pool->lock);

        if (aborted || col_idx >= pool->ctx->m0) {
            break;
        }

        if (solve_one_column(pool->ctx, col_idx, 1) != 0) {
            pthread_mutex_lock(&pool->lock);
            pool->ctx->oom_flag = 1;
            pthread_mutex_unlock(&pool->lock);
            break;
        }
    }
    return NULL;
}
#endif

/* Preconditions (enforced by R/fastclime.R):
 * SigmaInput_ is a finite d x d double matrix (d >= 1), lambdamin_ >= 0,
 * nlambda_ >= 1, compute_sparsity_ is scalar logical, nthreads_ >= 1. */
SEXP C_parametric(SEXP SigmaInput_, SEXP lambdamin_, SEXP nlambda_,
                  SEXP compute_sparsity_, SEXP nthreads_) {
    int coerce_sigma = !Rf_isReal(SigmaInput_);
    SEXP sigma_sexp = coerce_sigma
                          ? PROTECT(Rf_coerceVector(SigmaInput_, REALSXP))
                          : SigmaInput_;
    const double *SigmaInput = REAL(sigma_sexp);
    int m0 = Rf_ncols(sigma_sexp);
    double lambdamin = Rf_asReal(lambdamin_);
    int lambda_val = Rf_asInteger(nlambda_);
    int compute_sparsity = Rf_asLogical(compute_sparsity_) == TRUE;
    int nthreads = Rf_asInteger(nthreads_);

    int m = 2 * m0;
    int n = 2 * m0;
    int N_val = m + n;
    int nz = 0;

    double **LMATRIX = (double **)FC_CALLOC((size_t)m, sizeof(double *));
    for (int i = 0; i < m; i++) {
        LMATRIX[i] = (double *)FC_CALLOC((size_t)n, sizeof(double));
    }

    for (int i = 0; i < m0; i++) {
        for (int j = 0; j < m0; j++) {
            double v = SigmaInput[i * m0 + j];
            LMATRIX[i][j] = v;
            LMATRIX[i + m0][j] = -v;
            LMATRIX[i][j + m0] = -v;
            LMATRIX[i + m0][j + m0] = v;
            if (v != 0.0) {
                nz += 4;
            }
        }
    }

    double *a = (double *)FC_CALLOC((size_t)(nz + m), sizeof(double));
    int *ia = (int *)FC_CALLOC((size_t)(nz + m), sizeof(int));
    int *ka = (int *)FC_CALLOC((size_t)(n + m + 1), sizeof(int));
    double *c = (double *)FC_CALLOC((size_t)(n + m), sizeof(double));

    for (int i = 0; i < n; i++) {
        c[i] = -1.0;
    }

    /* Form sparse matrix A */
    int k = 0;
    for (int j = 0; j < n; j++) {
        ka[j] = k;
        for (int i = 0; i < m; i++) {
            if (LMATRIX[i][j] != 0.0) {
                a[k] = LMATRIX[i][j];
                ia[k] = i;
                k++;
            }
        }
    }
    ka[n] = k;

    for (int i = 0; i < m; i++) {
        FC_FREE(LMATRIX[i]);
    }
    FC_FREE(LMATRIX);

    /* Add slack variables */
    for (int i = 0, j = n; j < N_val; i++, j++) {
        a[k] = 1.0;
        ia[k] = i;
        k++;
        ka[j + 1] = k;
    }
    nz = k;

    /* Precompute shared read-only transpose once for all columns */
    double *at = (double *)FC_CALLOC((size_t)(nz + m), sizeof(double));
    int *iat = (int *)FC_CALLOC((size_t)(nz + m), sizeof(int));
    int *kat = (int *)FC_CALLOC((size_t)(m + 1), sizeof(int));
    fc_atnum(m, N_val, ka, ia, a, kat, iat, at);

    fc_col_path_t *paths =
        (fc_col_path_t *)FC_CALLOC((size_t)m0, sizeof(fc_col_path_t));

    fc_param_ctx_t ctx;
    ctx.m0 = m0;
    ctx.m = m;
    ctx.n = n;
    ctx.N_val = N_val;
    ctx.nz = nz;
    ctx.lambda_val = lambda_val;
    ctx.lambdamin = lambdamin;
    ctx.ia = ia;
    ctx.ka = ka;
    ctx.a = a;
    ctx.iat = iat;
    ctx.kat = kat;
    ctx.at = at;
    ctx.c = c;
    ctx.paths = paths;
    ctx.oom_flag = 0;

    if (nthreads == 1 || m0 == 1) {
        for (int col_idx = 0; col_idx < m0; col_idx++) {
            solve_one_column(&ctx, col_idx, 0);
        }
    } else {
#ifdef _OPENMP
        int eff_threads = nthreads < m0 ? nthreads : m0;
#pragma omp parallel for schedule(dynamic, 1) num_threads(eff_threads)
        for (int col_idx = 0; col_idx < m0; col_idx++) {
            int aborted;
#pragma omp atomic read
            aborted = ctx.oom_flag;
            if (!aborted) {
                if (solve_one_column(&ctx, col_idx, 1) != 0) {
#pragma omp atomic write
                    ctx.oom_flag = 1;
                }
            }
        }
#elif defined(FC_USE_PTHREADS)
        int eff_threads = nthreads < m0 ? nthreads : m0;
        int n_spawn = eff_threads - 1;
        fc_pthread_pool_t pool;
        pool.ctx = &ctx;
        pool.next_col = 0;
        pthread_mutex_init(&pool.lock, NULL);

        pthread_t *threads =
            (pthread_t *)FC_CALLOC((size_t)n_spawn, sizeof(pthread_t));
        int spawned = 0;
        for (int t = 0; t < n_spawn; t++) {
            if (pthread_create(&threads[spawned], NULL, fc_pthread_worker,
                               &pool) == 0) {
                spawned++;
            }
        }
        /* Main thread participates as worker 0 */
        fc_pthread_worker(&pool);
        for (int t = 0; t < spawned; t++) {
            pthread_join(threads[t], NULL);
        }
        FC_FREE(threads);
        pthread_mutex_destroy(&pool.lock);
#else
        for (int col_idx = 0; col_idx < m0; col_idx++) {
            solve_one_column(&ctx, col_idx, 0);
        }
#endif
    }

    /* Release shared solver structures before allocating R outputs */
    FC_FREE(a);
    FC_FREE(ia);
    FC_FREE(ka);
    FC_FREE(at);
    FC_FREE(iat);
    FC_FREE(kat);
    FC_FREE(c);

    if (ctx.oom_flag) {
        for (int col = 0; col < m0; col++) {
            fc_col_path_free(&paths[col]);
        }
        FC_FREE(paths);
        Rf_error("Memory allocation failed during parametric simplex solve");
    }

    int maxnlambda = 1;
    for (int col = 0; col < m0; col++) {
        if (paths[col].n_steps > maxnlambda) {
            maxnlambda = paths[col].n_steps;
        }
    }

    SEXP s_lambdamtx = PROTECT(Rf_allocMatrix(REALSXP, maxnlambda, m0));
    double *lam_ptr = REAL(s_lambdamtx);
    memset(lam_ptr, 0, (size_t)maxnlambda * (size_t)m0 * sizeof(double));

    SEXP s_icovlist = PROTECT(Rf_allocVector(VECSXP, maxnlambda));
    size_t mat_bytes = (size_t)m0 * (size_t)m0 * sizeof(double);
    for (int s = 0; s < maxnlambda; s++) {
        SEXP mat = Rf_allocMatrix(REALSXP, m0, m0);
        memset(REAL(mat), 0, mat_bytes);
        SET_VECTOR_ELT(s_icovlist, s, mat);
    }

    SEXP s_sparsity = R_NilValue;
    double *sp_ptr = NULL;
    if (compute_sparsity) {
        s_sparsity = PROTECT(Rf_allocVector(REALSXP, maxnlambda));
        sp_ptr = REAL(s_sparsity);
        memset(sp_ptr, 0, (size_t)maxnlambda * sizeof(double));
    }

    for (int col = 0; col < m0; col++) {
        fc_col_path_t *p = &paths[col];
        int n_steps = p->n_steps;

        memcpy(lam_ptr + (size_t)col * (size_t)maxnlambda, p->mu,
               (size_t)n_steps * sizeof(double));

        size_t col_off = (size_t)col * (size_t)m0;
        for (int s = 0; s < n_steps; s++) {
            double *col_dst = REAL(VECTOR_ELT(s_icovlist, s)) + col_off;
            int start = p->step_off[s];
            int end = p->step_off[s + 1];
            int offdiag_nz = 0;
            for (int idx_k = start; idx_k < end; idx_k++) {
                int row = p->idx[idx_k];
                col_dst[row] = p->val[idx_k];
                if (row != col) {
                    offdiag_nz++;
                }
            }
            if (compute_sparsity) {
                sp_ptr[s] += (double)offdiag_nz;
            }
        }

        if (n_steps < maxnlambda) {
            int last = n_steps - 1;
            int start = p->step_off[last];
            int end = p->step_off[last + 1];
            int last_offdiag_nz = 0;
            for (int idx_k = start; idx_k < end; idx_k++) {
                if (p->idx[idx_k] != col) {
                    last_offdiag_nz++;
                }
            }
            for (int s = n_steps; s < maxnlambda; s++) {
                double *col_dst = REAL(VECTOR_ELT(s_icovlist, s)) + col_off;
                for (int idx_k = start; idx_k < end; idx_k++) {
                    col_dst[p->idx[idx_k]] = p->val[idx_k];
                }
                if (compute_sparsity) {
                    sp_ptr[s] += (double)last_offdiag_nz;
                }
            }
        }

        fc_col_path_free(p);
    }
    FC_FREE(paths);

    if (compute_sparsity) {
        if (m0 > 1) {
            double denom = (double)m0 * (double)(m0 - 1);
            for (int s = 0; s < maxnlambda; s++) {
                sp_ptr[s] /= denom;
            }
        } else {
            for (int s = 0; s < maxnlambda; s++) {
                sp_ptr[s] = 0.0;
            }
        }
    }

    SEXP s_maxnlambda = PROTECT(Rf_ScalarInteger(maxnlambda));
    SEXP s_res = PROTECT(Rf_allocVector(VECSXP, 4));
    SEXP s_names = PROTECT(Rf_allocVector(STRSXP, 4));
    SET_STRING_ELT(s_names, 0, Rf_mkChar("maxnlambda"));
    SET_STRING_ELT(s_names, 1, Rf_mkChar("lambdamtx"));
    SET_STRING_ELT(s_names, 2, Rf_mkChar("icovlist"));
    SET_STRING_ELT(s_names, 3, Rf_mkChar("sparsity"));
    Rf_setAttrib(s_res, R_NamesSymbol, s_names);

    SET_VECTOR_ELT(s_res, 0, s_maxnlambda);
    SET_VECTOR_ELT(s_res, 1, s_lambdamtx);
    SET_VECTOR_ELT(s_res, 2, s_icovlist);
    SET_VECTOR_ELT(s_res, 3, s_sparsity);

    UNPROTECT((compute_sparsity ? 6 : 5) + coerce_sigma);
    return s_res;
}
