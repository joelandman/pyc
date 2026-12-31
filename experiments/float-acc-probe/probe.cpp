// probe.cpp — does a scalar-double accumulator + direct ob_fval getter beat
// CPython's boxed sum() on the matmul inner-sum shape?
//
// Standalone concept probe. Embeds the sysroot CPython (shared libpython, the
// same PEP-587 init sequence pyc's runtime uses), builds the EXACT matmul.py
// matrices as real PyObject lists, and times three implementations of the
// C = A@B inner sum, gated on bit-identity with the CPython baseline.
// No compiler changes; this answers "is the design worth pursuing" before any
// lowering/runtime investment.
//
// Variants (all compute the same C, boxed as a list-of-lists-of-floats):
//   (a) CPython baseline — the oracle shape:
//         [[sum(A[i][k]*B[k][j] for k in range(N)) for j in range(N)] for i in range(N)]
//       Every intermediate (running sum, each product) is a boxed float.
//   (b) C++ scalar-double accumulator, borrowed list access (PyList_GetItem)
//       + PyFloat_AsDouble. Boxes only the final C[i][j].
//   (c) C++ scalar-double accumulator, DIRECT ob_item/ob_fval reads with
//       exact-type checks (the "lightweight getter" design). Boxes only C[i][j].
//
// The decomposition tells us where the win is: (a)->(b) isolates the scalar
// accumulator; (b)->(c) isolates the direct getter.
//
// Usage:   probe [N]        (default N=1000, the matmul pin)
// Env:     PYC_SYSROOT      (default $HOME/opt/py-sysroots/cp314-3.14.7-tier1)
//          PROBE_RUNS       (timed runs per variant, default 3; min is reported)

#include <Python.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;

static double since(Clock::time_point t0) {
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

// ---- (b): scalar accumulator, borrowed list access + PyFloat_AsDouble ----
static PyObject* matmul_b(PyObject* A, PyObject* B, int N) {
    PyObject* C = PyList_New(N);
    for (int i = 0; i < N; i++) {
        PyObject* Ai = PyList_GetItem(A, i);          // borrowed
        PyObject* row = PyList_New(N);
        for (int j = 0; j < N; j++) {
            double s = 0.0;
            for (int k = 0; k < N; k++) {
                PyObject* a_ik = PyList_GetItem(Ai, k);   // borrowed
                PyObject* Bk   = PyList_GetItem(B, k);    // borrowed
                PyObject* b_kj = PyList_GetItem(Bk, j);   // borrowed
                s += PyFloat_AsDouble(a_ik) * PyFloat_AsDouble(b_kj);
            }
            PyList_SET_ITEM(row, j, PyFloat_FromDouble(s));  // box once
        }
        PyList_SET_ITEM(C, i, row);
    }
    return C;
}

// ---- (c): scalar accumulator, direct ob_item/ob_fval + exact checks ----
// Mirrors what a real lowering would emit: exact-list gate hoisted per row,
// exact-float gate per element, raw ob_fval read. Borrowed refs throughout.
static PyObject* matmul_c(PyObject* A, PyObject* B, int N) {
    if (!PyList_CheckExact(A) || !PyList_CheckExact(B)) {
        PyErr_SetString(PyExc_TypeError, "probe: A/B must be exact lists");
        return nullptr;
    }
    PyObject** a_rows = ((PyListObject*)A)->ob_item;
    PyObject** b_rows = ((PyListObject*)B)->ob_item;
    PyObject* C = PyList_New(N);
    for (int i = 0; i < N; i++) {
        PyObject* Ai = a_rows[i];
        if (!PyList_CheckExact(Ai)) {
            PyErr_SetString(PyExc_TypeError, "probe: row must be exact list");
            Py_DECREF(C);
            return nullptr;
        }
        PyObject** a_elems = ((PyListObject*)Ai)->ob_item;
        PyObject* row = PyList_New(N);
        for (int j = 0; j < N; j++) {
            double s = 0.0;
            for (int k = 0; k < N; k++) {
                PyObject* a_ik = a_elems[k];
                PyObject* Bk   = b_rows[k];
                PyObject* b_kj = ((PyListObject*)Bk)->ob_item[j];
                if (!PyFloat_CheckExact(a_ik) || !PyFloat_CheckExact(b_kj)) {
                    PyErr_SetString(PyExc_TypeError, "probe: element not exact float");
                    Py_DECREF(row);
                    Py_DECREF(C);
                    return nullptr;
                }
                s += ((PyFloatObject*)a_ik)->ob_fval
                   * ((PyFloatObject*)b_kj)->ob_fval;
            }
            PyList_SET_ITEM(row, j, PyFloat_FromDouble(s));  // box once
        }
        PyList_SET_ITEM(C, i, row);
    }
    return C;
}

// ---- (d): loop-restructured (i-k-j), scalar row array, box once ----
// For each row i: accumulate row[j] over k=0..N-1. This preserves the
// per-j summation order (k ascending, left-assoc), so it is bit-identical
// to (a). It reads B row-by-row (cache-friendly) instead of column-strided,
// and keeps the accumulator row in L1. Boxes each C[i][j] once.
static PyObject* matmul_d(PyObject* A, PyObject* B, int N) {
    if (!PyList_CheckExact(A) || !PyList_CheckExact(B)) {
        PyErr_SetString(PyExc_TypeError, "probe: A/B must be exact lists");
        return nullptr;
    }
    PyObject** a_rows = ((PyListObject*)A)->ob_item;
    PyObject** b_rows = ((PyListObject*)B)->ob_item;
    PyObject* C = PyList_New(N);
    std::vector<double> row(N);
    for (int i = 0; i < N; i++) {
        PyObject* Ai = a_rows[i];
        if (!PyList_CheckExact(Ai)) {
            PyErr_SetString(PyExc_TypeError, "probe: row must be exact list");
            Py_DECREF(C);
            return nullptr;
        }
        PyObject** a_elems = ((PyListObject*)Ai)->ob_item;
        std::fill(row.begin(), row.end(), 0.0);
        for (int k = 0; k < N; k++) {
            PyObject* a_ik = a_elems[k];
            PyObject* Bk = b_rows[k];
            if (!PyFloat_CheckExact(a_ik) || !PyList_CheckExact(Bk)) {
                PyErr_SetString(PyExc_TypeError, "probe: bad A-elem / B-row");
                Py_DECREF(C);
                return nullptr;
            }
            double a_val = ((PyFloatObject*)a_ik)->ob_fval;
            PyObject** b_elems = ((PyListObject*)Bk)->ob_item;
            for (int j = 0; j < N; j++) {
                PyObject* b_kj = b_elems[j];
                if (!PyFloat_CheckExact(b_kj)) {
                    PyErr_SetString(PyExc_TypeError,
                                    "probe: element not exact float");
                    Py_DECREF(C);
                    return nullptr;
                }
                row[j] += a_val * ((PyFloatObject*)b_kj)->ob_fval;
            }
        }
        PyObject* crow = PyList_New(N);
        for (int j = 0; j < N; j++) {
            PyList_SET_ITEM(crow, j, PyFloat_FromDouble(row[j]));
        }
        PyList_SET_ITEM(C, i, crow);
    }
    return C;
}

// ---- (e): pyc-fusion-faithful per-element access ----
// Mirrors what pyc's float fusion would emit per element, on the SAME i-j-k
// order + scalar accumulator as (c), so (e)-(c) isolates the per-element
// ACCESS overhead pyc pays and the probe's raw ob_item/ob_fval does not:
//   - IntBox(k): the i64 loop var boxed to a PyLong key (PyLong_FromLongLong)
//   - ListGet: exact-list + exact-int-key + bounds check + PyList_GET_ITEM +
//     Py_INCREF (mirrors pyc_rt_list_get); the new ref is DECREF'd later
//   - FloatUnbox: PyFloat_CheckExact + ob_fval (mirrors pyc_rt_unbox_float)
// A[i] is hoisted per row (loop-invariant); j is boxed once per (i,j) (a
// captured value in pyc, boxed at the call site); only k is boxed per iter.
static PyObject* pyc_list_get(PyObject* obj, PyObject* key) {
    if (!PyList_CheckExact(obj) || !PyLong_CheckExact(key)) {
        PyErr_SetString(PyExc_TypeError, "probe-e: list_get miss");
        return nullptr;
    }
    Py_ssize_t idx = PyLong_AsSsize_t(key);
    if (idx == -1 && PyErr_Occurred()) return nullptr;
    if (idx < 0 || idx >= PyList_GET_SIZE(obj)) {
        PyErr_SetString(PyExc_IndexError, "probe-e: index out of range");
        return nullptr;
    }
    PyObject* item = PyList_GET_ITEM(obj, idx);
    Py_INCREF(item);
    return item;
}
static double pyc_unbox_float(PyObject* o) {
    if (!PyFloat_CheckExact(o)) {
        PyErr_SetString(PyExc_TypeError, "probe-e: unbox_float miss");
        return 0.0;  // error set; caller checks PyErr_Occurred
    }
    return PyFloat_AS_DOUBLE(o);
}
static PyObject* matmul_e(PyObject* A, PyObject* B, int N) {
    PyObject* C = PyList_New(N);
    for (int i = 0; i < N; i++) {
        PyObject* ib = PyLong_FromLongLong(i);
        PyObject* Ai = pyc_list_get(A, ib);          // A[i], hoisted per row
        Py_DECREF(ib);
        if (!Ai) { Py_DECREF(C); return nullptr; }
        PyObject* row = PyList_New(N);
        for (int j = 0; j < N; j++) {
            PyObject* jb = PyLong_FromLongLong(j);   // j boxed once per (i,j)
            double s = 0.0;
            for (int k = 0; k < N; k++) {
                PyObject* kb = PyLong_FromLongLong(k);   // IntBox(k) per iter
                PyObject* a_ik = pyc_list_get(Ai, kb);   // A[i][k]
                PyObject* Bk   = pyc_list_get(B, kb);    // B[k]
                PyObject* b_kj = pyc_list_get(Bk, jb);   // B[k][j]
                double da = pyc_unbox_float(a_ik);
                double db = pyc_unbox_float(b_kj);
                Py_DECREF(a_ik); Py_DECREF(Bk); Py_DECREF(b_kj); Py_DECREF(kb);
                s += da * db;
            }
            PyList_SET_ITEM(row, j, PyFloat_FromDouble(s));  // box once
            Py_DECREF(jb);
        }
        PyList_SET_ITEM(C, i, row);
        Py_DECREF(Ai);
    }
    return C;
}

// ---- (f): pyc-fusion access with an i64-keyed list-get (no PyLong boxing) ----
// Identical to (e) except the list access takes a raw Py_ssize_t index, exactly
// as the proposed pyc_rt_list_get_i64 helper would. (e) - (f) isolates the
// per-element key-boxing cost the helper removes; (f) - (c) is the residual
// ListGet-check + refcount overhead that remains even with i64 keys.
static PyObject* pyc_list_get_i64(PyObject* obj, Py_ssize_t idx) {
    if (!PyList_CheckExact(obj)) {
        PyErr_SetString(PyExc_TypeError, "probe-f: list_get miss");
        return nullptr;
    }
    if (idx < 0 || idx >= PyList_GET_SIZE(obj)) {
        PyErr_SetString(PyExc_IndexError, "probe-f: index out of range");
        return nullptr;
    }
    PyObject* item = PyList_GET_ITEM(obj, idx);
    Py_INCREF(item);
    return item;
}
static PyObject* matmul_f(PyObject* A, PyObject* B, int N) {
    PyObject* C = PyList_New(N);
    for (int i = 0; i < N; i++) {
        PyObject* Ai = pyc_list_get_i64(A, i);       // A[i], raw idx
        if (!Ai) { Py_DECREF(C); return nullptr; }
        PyObject* row = PyList_New(N);
        for (int j = 0; j < N; j++) {
            double s = 0.0;
            for (int k = 0; k < N; k++) {
                PyObject* a_ik = pyc_list_get_i64(Ai, k);
                PyObject* Bk   = pyc_list_get_i64(B, k);
                PyObject* b_kj = pyc_list_get_i64(Bk, j);
                double da = pyc_unbox_float(a_ik);
                double db = pyc_unbox_float(b_kj);
                Py_DECREF(a_ik); Py_DECREF(Bk); Py_DECREF(b_kj);
                s += da * db;
            }
            PyList_SET_ITEM(row, j, PyFloat_FromDouble(s));
        }
        PyList_SET_ITEM(C, i, row);
        Py_DECREF(Ai);
    }
    return C;
}

// ---- bit-identity check: every variant vs the CPython baseline, element-wise
static bool verify(PyObject* Ca, PyObject* Cb, PyObject* Cc, PyObject* Cd,
                   PyObject* Ce, int N, std::string& first_mismatch) {
    for (int i = 0; i < N; i++) {
        PyObject* ra = PyList_GetItem(Ca, i);
        PyObject* rb = PyList_GetItem(Cb, i);
        PyObject* rc = PyList_GetItem(Cc, i);
        PyObject* rd = Cd ? PyList_GetItem(Cd, i) : nullptr;
        PyObject* re = Ce ? PyList_GetItem(Ce, i) : nullptr;
        for (int j = 0; j < N; j++) {
            double va = PyFloat_AsDouble(PyList_GetItem(ra, j));
            double vb = PyFloat_AsDouble(PyList_GetItem(rb, j));
            double vc = PyFloat_AsDouble(PyList_GetItem(rc, j));
            double vd = rd ? PyFloat_AsDouble(PyList_GetItem(rd, j)) : va;
            double ve = re ? PyFloat_AsDouble(PyList_GetItem(re, j)) : va;
            // data is well-behaved positive floats (no NaN/-0), so == is a
            // valid bit-identity check; also compare raw bits for rigor.
            uint64_t ba, bb, bc, bd, be;
            memcpy(&ba, &va, 8); memcpy(&bb, &vb, 8);
            memcpy(&bc, &vc, 8); memcpy(&bd, &vd, 8);
            memcpy(&be, &ve, 8);
            if (ba != bb || ba != bc || ba != be
                || (rd && ba != bd) || (re && ba != be)) {
                char buf[200];
                snprintf(buf, sizeof buf,
                         "C[%d][%d]: oracle=%a b=%a c=%a d=%a e=%a",
                         i, j, va, vb, vc, vd, ve);
                first_mismatch = buf;
                return false;
            }
        }
    }
    return true;
}

static double run_min(std::vector<double>& v) {
    return *std::min_element(v.begin(), v.end());
}

int main(int argc, char** argv) {
    int N = (argc > 1) ? atoi(argv[1]) : 1000;
    int runs = 3;
    if (const char* e = getenv("PROBE_RUNS")) runs = atoi(e);
    if (runs < 1) runs = 1;

    const char* sr_env = getenv("PYC_SYSROOT");
    std::string sysroot = sr_env ? sr_env
        : (std::string(getenv("HOME") ? getenv("HOME") : "/root")
           + "/opt/py-sysroots/cp314-3.14.7-tier1");

    // ---- embed CPython (pyc's PEP-587 init sequence) ----
    PyConfig config;
    PyConfig_InitPythonConfig(&config);
    config.parse_argv = 0;
    config.install_signal_handlers = 0;
    config.write_bytecode = 0;
    PyStatus status = PyConfig_SetBytesString(&config, &config.home,
                                              sysroot.c_str());
    if (PyStatus_Exception(status)) {
        fprintf(stderr, "probe: config home failed: %s\n",
                status.err_msg ? status.err_msg : "(none)");
        return 2;
    }
    status = PyConfig_SetBytesArgv(&config, argc, argv);
    if (PyStatus_Exception(status)) {
        fprintf(stderr, "probe: config argv failed: %s\n",
                status.err_msg ? status.err_msg : "(none)");
        return 2;
    }
    status = Py_InitializeFromConfig(&config);
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) {
        fprintf(stderr, "probe: interpreter init failed: %s\n",
                status.err_msg ? status.err_msg : "(none)");
        return 2;
    }

    PyObject* main_mod = PyImport_AddModule("__main__");
    PyObject* dict = PyModule_GetDict(main_mod);

    // ---- build A, B exactly as matmul.py (timed: shared by all variants,
    //      used for the full-workload projection) ----
    double build_time = 0.0;
    {
        std::string src =
            "N = " + std::to_string(N) + "\n"
            "A = [[float((i*31 + j*17) % 97) for j in range(N)] for i in range(N)]\n"
            "B = [[float((i*7 + j*23) % 89) for j in range(N)] for i in range(N)]\n";
        auto tb0 = Clock::now();
        PyObject* r = PyRun_String(src.c_str(), Py_file_input, dict, dict);
        build_time = since(tb0);
        if (!r) { PyErr_Print(); Py_Finalize(); return 2; }
        Py_DECREF(r);
    }
    PyObject* A = PyDict_GetItemString(dict, "A");   // borrowed
    PyObject* B = PyDict_GetItemString(dict, "B");   // borrowed
    if (!A || !B) { fprintf(stderr, "probe: A/B missing\n"); return 2; }

    // fingerprint of A (checksum-of-work, same idea as matmul.py's printed
    // sum) so we can confirm the matrices are the pinned ones.
    {
        PyObject* r = PyRun_String("sum(sum(row) for row in A)",
                                   Py_eval_input, dict, dict);
        if (!r) { PyErr_Print(); Py_Finalize(); return 2; }
        double fp = PyFloat_AsDouble(r);
        printf("probe: fingerprint(sum of A) = %.6f\n", fp);
        Py_DECREF(r);
    }

    printf("probe: N=%d  runs=%d  sysroot=%s\n", N, runs, sysroot.c_str());
    fflush(stdout);

    // ---- (a): CPython baseline, compile once then eval ----
    const char* expr =
        "[[sum(A[i][k] * B[k][j] for k in range(N)) for j in range(N)] "
        "for i in range(N)]";
    PyObject* code_a = Py_CompileString(expr, "<probe_a>", Py_eval_input);
    if (!code_a) { PyErr_Print(); Py_Finalize(); return 2; }

    std::vector<double> ta, tb, tc, td, te, tf;
    PyObject *Ca = nullptr, *Cb = nullptr, *Cc = nullptr, *Cd = nullptr,
             *Ce = nullptr, *Cf = nullptr;

    // warmup (discarded)
    Ca = (PyObject*)PyEval_EvalCode(code_a, dict, dict);
    if (!Ca) { PyErr_Print(); return 2; }
    Cb = matmul_b(A, B, N);
    if (!Cb) { PyErr_Print(); return 2; }
    Cc = matmul_c(A, B, N);
    if (!Cc) { PyErr_Print(); return 2; }
    Cd = matmul_d(A, B, N);
    if (!Cd) { PyErr_Print(); return 2; }
    Ce = matmul_e(A, B, N);
    if (!Ce) { PyErr_Print(); return 2; }
    Cf = matmul_f(A, B, N);
    if (!Cf) { PyErr_Print(); return 2; }

    for (int r = 0; r < runs; r++) {
        auto t0 = Clock::now();
        PyObject* c = (PyObject*)PyEval_EvalCode(code_a, dict, dict);
        double el = since(t0);
        if (!c) { PyErr_Print(); return 2; }
        ta.push_back(el);
        Py_DECREF(Ca);
        Ca = c;

        t0 = Clock::now();
        PyObject* cb = matmul_b(A, B, N);
        el = since(t0);
        if (!cb) { PyErr_Print(); return 2; }
        tb.push_back(el);
        Py_DECREF(Cb);
        Cb = cb;

        t0 = Clock::now();
        PyObject* cc = matmul_c(A, B, N);
        el = since(t0);
        if (!cc) { PyErr_Print(); return 2; }
        tc.push_back(el);
        Py_DECREF(Cc);
        Cc = cc;

        t0 = Clock::now();
        PyObject* cd = matmul_d(A, B, N);
        el = since(t0);
        if (!cd) { PyErr_Print(); return 2; }
        td.push_back(el);
        Py_DECREF(Cd);
        Cd = cd;

        t0 = Clock::now();
        PyObject* ce = matmul_e(A, B, N);
        el = since(t0);
        if (!ce) { PyErr_Print(); return 2; }
        te.push_back(el);
        Py_DECREF(Ce);
        Ce = ce;

        t0 = Clock::now();
        PyObject* cf = matmul_f(A, B, N);
        el = since(t0);
        if (!cf) { PyErr_Print(); return 2; }
        tf.push_back(el);
        Py_DECREF(Cf);
        Cf = cf;
    }

    double ma = run_min(ta), mb = run_min(tb), mc = run_min(tc),
           md = run_min(td), me = run_min(te), mf = run_min(tf);

    // ---- bit-identity gate ----
    std::string mismatch;
    bool ok = verify(Ca, Cb, Cc, Cd, Ce, N, mismatch);
    // (f) does the same math as (e); verify it against the oracle directly.
    for (int i = 0; i < N && ok; i++) {
        PyObject* rf = PyList_GetItem(Cf, i);
        PyObject* ra = PyList_GetItem(Ca, i);
        for (int j = 0; j < N; j++) {
            uint64_t bff, baa;
            double vf = PyFloat_AsDouble(PyList_GetItem(rf, j));
            double vaa = PyFloat_AsDouble(PyList_GetItem(ra, j));
            memcpy(&bff, &vf, 8); memcpy(&baa, &vaa, 8);
            if (bff != baa) { ok = false; break; }
        }
    }

    printf("\n=== results (min of %d, seconds) ===\n", runs);
    printf("  (a) CPython boxed sum()         : %8.4f   [baseline]\n", ma);
    printf("  (b) scalar-acc + AsDouble       : %8.4f   speedup vs (a): %.3fx\n",
           mb, ma / mb);
    printf("  (c) scalar-acc + direct fval    : %8.4f   speedup vs (a): %.3fx\n",
           mc, ma / mc);
    printf("  (d) restructured i-k-j + fval   : %8.4f   speedup vs (a): %.3fx\n",
           md, ma / md);
    printf("  (e) pyc-fusion access (boxed)   : %8.4f   speedup vs (a): %.3fx\n",
           me, ma / me);
    printf("  (f) pyc-fusion access (i64 key) : %8.4f   speedup vs (a): %.3fx\n",
           mf, ma / mf);
    printf("  (b) vs (c) [getter isolate]     : %.3fx\n", mb / mc);
    printf("  (c) vs (d) [restructure gain]   : %.3fx\n", mc / md);
    printf("  (e) vs (c) [access overhead]    : (e) is %.3fx SLOWER than (c)\n",
           me / mc);
    printf("  (e) vs (f) [key-boxing cost]    : (e) is %.3fx SLOWER than (f)\n",
           me / mf);
    printf("  (f) vs (c) [residual access]    : (f) is %.3fx SLOWER than (c)\n",
           mf / mc);
    printf("\n  bit-identity (a==b==c==d==e==f): %s\n", ok ? "PASS" : "FAIL");
    if (!ok) printf("  first mismatch: %s\n", mismatch.c_str());

    // ---- full-workload projection: map onto matmul.py's shape.
    //      build() is shared (CPython) and the checksum-of-work is O(N^2);
    //      the C computation below is the O(N^3) dominant term.
    printf("\n=== full-workload projection (shared build = %.3fs) ===\n",
           build_time);
    printf("  oracle-shaped full (build + C_a)      = %7.3fs\n",
           build_time + ma);
    printf("  (c) full (build + C_c)                = %7.3fs  -> %.3fx vs oracle\n",
           build_time + mc, (build_time + ma) / (build_time + mc));
    printf("  (d) full (build + C_d)                = %7.3fs  -> %.3fx vs oracle\n",
           build_time + md, (build_time + ma) / (build_time + md));

    // cleanup
    Py_DECREF(Ca); Py_DECREF(Cb); Py_DECREF(Cc); Py_DECREF(Cd);
    Py_DECREF(code_a);
    Py_Finalize();

    double best = std::min(mc, md);
    printf("\nVERDICT: %s\n",
           ok ? (ma / best > 1.05 ? "design WINS (headroom confirmed)"
                                  : "design marginal (<=5% over baseline)")
              : "design INVALID (numerical divergence)");
    return ok ? 0 : 1;
}