#pragma once

#include <cmath>
#include <vector>

namespace adtest {

// Central finite-difference gradient of a scalar function f(x) at x.
// `f` is any callable `double(const std::vector<double>&)`.
template <class F>
inline std::vector<double> centralGradient(F&& f, const std::vector<double>& x,
                                          double h = 1e-6) {
    std::vector<double> g(x.size());
    for (std::size_t j = 0; j < x.size(); ++j) {
        std::vector<double> xp = x, xm = x;
        xp[j] += h;
        xm[j] -= h;
        g[j] = (f(xp) - f(xm)) / (2.0 * h);
    }
    return g;
}

// Central finite-difference Hessian-vector product:
//   H v ~= ( grad f(x + h v) - grad f(x - h v) ) / (2 h)
// where `gradF(x)` returns the exact (Tape) first-order gradient.
template <class GradF>
inline std::vector<double> centralHvp(GradF&& gradF, const std::vector<double>& x,
                                      const std::vector<double>& v, double h = 1e-5) {
    std::vector<double> xp(x.size()), xm(x.size());
    for (std::size_t j = 0; j < x.size(); ++j) {
        xp[j] = x[j] + h * v[j];
        xm[j] = x[j] - h * v[j];
    }
    std::vector<double> gp = gradF(xp);
    std::vector<double> gm = gradF(xm);
    std::vector<double> hv(x.size());
    for (std::size_t j = 0; j < x.size(); ++j) hv[j] = (gp[j] - gm[j]) / (2.0 * h);
    return hv;
}

// Dense central-difference Hessian entry via second derivatives.
template <class F>
inline std::vector<std::vector<double>> centralHessian(F&& f, const std::vector<double>& x,
                                                       double h = 1e-5) {
    std::size_t n = x.size();
    std::vector<std::vector<double>> H(n, std::vector<double>(n, 0.0));
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i; j < n; ++j) {
            if (i == j) {
                std::vector<double> xp = x, xm = x;
                xp[i] += h;
                xm[i] -= h;
                H[i][i] = (f(xp) - 2.0 * f(x) + f(xm)) / (h * h);
            } else {
                std::vector<double> xpp = x, xpm = x, xmp = x, xmm = x;
                xpp[i] += h; xpp[j] += h;
                xpm[i] += h; xpm[j] -= h;
                xmp[i] -= h; xmp[j] += h;
                xmm[i] -= h; xmm[j] -= h;
                H[i][j] = H[j][i] =
                    (f(xpp) - f(xpm) - f(xmp) + f(xmm)) / (4.0 * h * h);
            }
        }
    }
    return H;
}

}  // namespace adtest
