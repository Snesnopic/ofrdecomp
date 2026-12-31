// LDLT solve shared by all the least-squares predictors (FUN_00012ca0, FUN_000152c0).
// the reference works row by row; here the columns come first, so that whole rows of the factor can
// be updated at once. every element still gets the same subtractions, on the same products, in the
// same order, which is what keeps the results bit-identical.
#include "../../include/optimfrog_decoder.h"
#include "../../include/ofr_simd.h"
#include <cmath>

static constexpr double PIVOT_MIN = 7.62939453125e-06;   // 2^-17

bool ofr_solve_ldlt(double* m, size_t stride, double* x, int size) {
    static constexpr size_t BLOCK = 4;
    const size_t n = (size_t)size;
    double diag[OFR_MAX_ORDER + 1], scaled[BLOCK][OFR_MAX_ORDER + 1];

    // the upper triangle is free: mirror the matrix there, column j becomes the contiguous row j
    for (size_t i = 0; i < n; i++) {
        diag[i] = m[i * stride + i];
        for (size_t j = 0; j < i; j++) m[j * stride + i] = m[i * stride + j];
    }

    for (size_t first = 0; first < n; first += BLOCK) {
        const size_t last = std::min(first + BLOCK, n);
        for (size_t k = first; k < last; k++) {
            double* row = m + k * stride;
            for (size_t p = first; p < k; p++) {
                const double* prev = scaled[p - first];
                const double f = m[p * stride + k];
                size_t i = k + 1;
                for (; i + 2 <= n; i += 2) store2(row + i, load2(row + i) - load2(prev + i) * set2(f));
                for (; i < n; i++) row[i] -= prev[i] * f;
            }
            const double d = diag[k];
            if (std::abs(d) < PIVOT_MIN) return false;

            double* t = scaled[k - first];
            const double y = x[k];
            size_t i = k + 1;
            for (; i + 2 <= n; i += 2) {
                const f64x2 l = load2(row + i) / set2(d);
                store2(row + i, l);
                store2(t + i, l * set2(d));
                store2(diag + i, load2(diag + i) - l * l * set2(d));
                store2(x + i, load2(x + i) - l * set2(y));
            }
            for (; i < n; i++) {
                const double l = row[i] / d;
                row[i] = l;
                t[i] = l * d;
                diag[i] -= l * l * d;
                x[i] -= l * y;
            }
        }
        for (size_t j = last; j < n; j++) {
            double* row = m + j * stride;
            const double f0 = m[first * stride + j], f1 = m[(first + 1) * stride + j];
            const double f2 = m[(first + 2) * stride + j], f3 = m[(first + 3) * stride + j];
            size_t i = j + 1;
            for (; i + 2 <= n; i += 2) {
                f64x2 v = load2(row + i);
                v = v - load2(scaled[0] + i) * set2(f0);
                v = v - load2(scaled[1] + i) * set2(f1);
                v = v - load2(scaled[2] + i) * set2(f2);
                v = v - load2(scaled[3] + i) * set2(f3);
                store2(row + i, v);
            }
            for (; i < n; i++)
                row[i] = (((row[i] - scaled[0][i] * f0) - scaled[1][i] * f1) - scaled[2][i] * f2) - scaled[3][i] * f3;
        }
    }

    // back substitution: each value starts from the one just found, so this is a chain
    for (size_t i = n; i-- > 0;) {
        const double* row = m + i * stride;
        double v = x[i] / diag[i];
        for (size_t k = i + 1; k < n; k++) v -= row[k] * x[k];
        x[i] = v;
    }
    return true;
}
