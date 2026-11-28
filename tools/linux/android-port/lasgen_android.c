// liblasgen.so: the game code generator (tools/gen.py) on the phone - an executable, named like a library because an
// APK's lib folder takes only lib*.so, and that folder is the one place an app may run a program from (W^X on its data
// folders). runtime/gamebuild.c starts it as it starts lasgen on the desktop, with gen.py's own arguments.
//
// Python is CPython's official Android build (python.org, 3.14: libpython3.14.so beside this in the lib folder, found
// through $ORIGIN), its standard library unpacked by runtime/platform/android.c into <res>/python, the generator's
// sources into <res>/lasgen (LARECOMP_RESOURCE_DIR, inherited from the app). lasgen_android.py sets the stage - the
// same stand-ins the desktop's frozen lasgen uses - and runs gen.py. The one native module the generator needs, lz4's
// block decompression (tools/nso.py), is built in here: the runtime's own LZ4 decoder (runtime/loader.c), not a
// cross-built python-lz4. Hash seed 0, as lasgen.spec: the same output every run.
// Built by tools/linux/android-port/build_lasgen_android.sh.
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// (runtime/loader.c rt_lz4_decompress, unchanged: an LZ4 block, no frame)
static size_t lz4_block(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
    const uint8_t *s = src, *se = src + srclen;
    uint8_t *d = dst, *de = dst + dstlen;
    while (s < se) {
        uint8_t tok = *s++;
        size_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { b = *s++; lit += b; } while (b == 255); }
        if (d + lit > de || s + lit > se) break;
        memcpy(d, s, lit);
        d += lit; s += lit;
        if (s >= se) break;
        size_t off = s[0] | (s[1] << 8);
        s += 2;
        size_t ml = tok & 15;
        if (ml == 15) { uint8_t b; do { b = *s++; ml += b; } while (b == 255); }
        ml += 4;
        uint8_t *m = d - off;
        if (m < dst || d + ml > de) break;
        while (ml--) *d++ = *m++;
    }
    return d - dst;
}

// _lasgen_lz4.decompress(data, uncompressed_size) -> bytes, as lz4.block.decompress is called by tools/nso.py
static PyObject *py_decompress(PyObject *self, PyObject *args, PyObject *kw) {
    (void)self;
    static char *names[] = {"data", "uncompressed_size", NULL};
    Py_buffer in;
    Py_ssize_t size = -1;
    if (!PyArg_ParseTupleAndKeywords(args, kw, "y*|n", names, &in, &size)) return NULL;
    if (size < 0) {
        PyBuffer_Release(&in);
        PyErr_SetString(PyExc_ValueError, "uncompressed_size is required");
        return NULL;
    }
    PyObject *out = PyBytes_FromStringAndSize(NULL, size);
    if (!out) { PyBuffer_Release(&in); return NULL; }
    size_t got = lz4_block((const uint8_t *)in.buf, (size_t)in.len, (uint8_t *)PyBytes_AS_STRING(out), (size_t)size);
    PyBuffer_Release(&in);
    if ((Py_ssize_t)got != size) {
        Py_DECREF(out);
        return PyErr_Format(PyExc_ValueError, "lz4: %zu of %zd bytes decompressed", got, size);
    }
    return out;
}

static PyMethodDef lz4_methods[] = {
    {"decompress", (PyCFunction)(void (*)(void))py_decompress, METH_VARARGS | METH_KEYWORDS, NULL},
    {NULL, NULL, 0, NULL},
};
static struct PyModuleDef lz4_module = {PyModuleDef_HEAD_INIT, "_lasgen_lz4", NULL, -1, lz4_methods};
static PyObject *init_lz4(void) { return PyModule_Create(&lz4_module); }

static int fail(PyStatus st, PyConfig *c) {
    PyConfig_Clear(c);
    if (PyStatus_IsExit(st)) return st.exitcode;
    Py_ExitStatusException(st);
    return 1;
}

int main(int argc, char **argv) {
    const char *res = getenv("LARECOMP_RESOURCE_DIR");
    if (!res || !*res) { fprintf(stderr, "lasgen: LARECOMP_RESOURCE_DIR is not set\n"); return 2; }
    char home[1100], boot[1100];
    snprintf(home, sizeof home, "%s/python", res);
    snprintf(boot, sizeof boot, "%s/lasgen/tools/lasgen_android.py", res);
    if (PyImport_AppendInittab("_lasgen_lz4", init_lz4) < 0) { fprintf(stderr, "lasgen: no lz4 module\n"); return 2; }

    PyConfig c;
    PyConfig_InitIsolatedConfig(&c);  // (nothing from the environment or a site folder: only what is shipped)
    PyStatus st = PyConfig_SetBytesString(&c, &c.home, home);
    if (PyStatus_Exception(st)) return fail(st, &c);
    c.use_hash_seed = 1, c.hash_seed = 0;
    c.write_bytecode = 1;  // (the .pyc next to the sources in <res>: the next build starts faster)
    c.buffered_stdio = 0;  // (the progress lines go to a log the start screen reads while it runs)
    c.install_signal_handlers = 1;
    // argv: the bootstrap, then gen.py's own arguments (lasgen_android.py puts gen.py in sys.argv[0])
    char **av = malloc(sizeof *av * (size_t)(argc + 1));
    av[0] = boot;
    for (int i = 1; i < argc; i++) av[i] = argv[i];
    av[argc] = NULL;
    st = PyConfig_SetBytesArgv(&c, argc, av);
    if (PyStatus_Exception(st)) return fail(st, &c);
    st = PyConfig_SetBytesString(&c, &c.run_filename, boot);
    if (PyStatus_Exception(st)) return fail(st, &c);
    st = Py_InitializeFromConfig(&c);
    if (PyStatus_Exception(st)) return fail(st, &c);
    PyConfig_Clear(&c);
    return Py_RunMain();
}
