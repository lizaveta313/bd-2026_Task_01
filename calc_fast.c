#define PY_SSIZE_T_CLEAN
#define _GNU_SOURCE

#include <Python.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_WORKERS 1024
#define TARGET_TOTAL_BUFFER (256ULL * 1024ULL * 1024ULL)
#define MAX_BUFFER_PER_WORKER (16ULL * 1024ULL * 1024ULL)
#define MIN_BUFFER_PER_WORKER (1ULL * 1024ULL * 1024ULL)
#define BATCH_VALUES (1ULL << 20)

typedef struct {
    int fd;
    uint64_t start_byte;
    uint64_t byte_count;
    size_t buffer_size;
    uint64_t sum_hi;
    uint64_t sum_lo;
    uint32_t min_value;
    uint32_t max_value;
    int error_code;
} Worker;

static inline uint32_t load_be32(const unsigned char *ptr) {
    uint32_t value;
    memcpy(&value, ptr, sizeof(value));

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap32(value);
#else
    return ((value & 0x000000FFU) << 24) |
           ((value & 0x0000FF00U) << 8) |
           ((value & 0x00FF0000U) >> 8) |
           ((value & 0xFF000000U) >> 24);
#endif
#elif defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    return value;
#else
    return ((uint32_t)ptr[0] << 24) |
           ((uint32_t)ptr[1] << 16) |
           ((uint32_t)ptr[2] << 8) |
           (uint32_t)ptr[3];
#endif
}

static int pread_exact(int fd, unsigned char *buffer, size_t size, uint64_t offset) {
    size_t done = 0;

    while (done < size) {
        ssize_t got = pread(fd, buffer + done, size - done, (off_t)(offset + done));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno ? errno : EIO;
        }
        if (got == 0) {
            return EIO;
        }
        done += (size_t)got;
    }

    return 0;
}

static void process_words(
    const unsigned char *buffer,
    uint64_t values,
    unsigned __int128 *sum,
    uint32_t *minimum,
    uint32_t *maximum
) {
    const unsigned char *ptr = buffer;
    uint64_t remaining = values;

    while (remaining > 0) {
        uint64_t batch = remaining > BATCH_VALUES ? BATCH_VALUES : remaining;
        uint64_t i = 0;
        uint64_t s0 = 0;
        uint64_t s1 = 0;
        uint64_t s2 = 0;
        uint64_t s3 = 0;
        uint64_t s4 = 0;
        uint64_t s5 = 0;
        uint64_t s6 = 0;
        uint64_t s7 = 0;

        for (; i + 8 <= batch; i += 8) {
            uint32_t v0 = load_be32(ptr);
            uint32_t v1 = load_be32(ptr + 4);
            uint32_t v2 = load_be32(ptr + 8);
            uint32_t v3 = load_be32(ptr + 12);
            uint32_t v4 = load_be32(ptr + 16);
            uint32_t v5 = load_be32(ptr + 20);
            uint32_t v6 = load_be32(ptr + 24);
            uint32_t v7 = load_be32(ptr + 28);

            s0 += v0;
            s1 += v1;
            s2 += v2;
            s3 += v3;
            s4 += v4;
            s5 += v5;
            s6 += v6;
            s7 += v7;

            *minimum = v0 < *minimum ? v0 : *minimum;
            *minimum = v1 < *minimum ? v1 : *minimum;
            *minimum = v2 < *minimum ? v2 : *minimum;
            *minimum = v3 < *minimum ? v3 : *minimum;
            *minimum = v4 < *minimum ? v4 : *minimum;
            *minimum = v5 < *minimum ? v5 : *minimum;
            *minimum = v6 < *minimum ? v6 : *minimum;
            *minimum = v7 < *minimum ? v7 : *minimum;

            *maximum = v0 > *maximum ? v0 : *maximum;
            *maximum = v1 > *maximum ? v1 : *maximum;
            *maximum = v2 > *maximum ? v2 : *maximum;
            *maximum = v3 > *maximum ? v3 : *maximum;
            *maximum = v4 > *maximum ? v4 : *maximum;
            *maximum = v5 > *maximum ? v5 : *maximum;
            *maximum = v6 > *maximum ? v6 : *maximum;
            *maximum = v7 > *maximum ? v7 : *maximum;

            ptr += 32;
        }

        for (; i < batch; i++) {
            uint32_t value = load_be32(ptr);
            s0 += value;
            *minimum = value < *minimum ? value : *minimum;
            *maximum = value > *maximum ? value : *maximum;
            ptr += 4;
        }

        *sum += (unsigned __int128)s0 + s1 + s2 + s3 + s4 + s5 + s6 + s7;
        remaining -= batch;
    }
}

static void *worker_main(void *arg) {
    Worker *worker = (Worker *)arg;
    unsigned char *buffer = NULL;
    unsigned __int128 total = 0;
    uint32_t minimum = UINT32_MAX;
    uint32_t maximum = 0;
    uint64_t offset = worker->start_byte;
    uint64_t remaining = worker->byte_count;
    int rc;

    rc = posix_memalign((void **)&buffer, 64, worker->buffer_size);
    if (rc != 0) {
        worker->error_code = rc;
        return NULL;
    }

    while (remaining > 0) {
        size_t to_read = worker->buffer_size;
        if ((uint64_t)to_read > remaining) {
            to_read = (size_t)remaining;
        }
        to_read &= ~(size_t)3;

        rc = pread_exact(worker->fd, buffer, to_read, offset);
        if (rc != 0) {
            free(buffer);
            worker->error_code = rc;
            return NULL;
        }

        process_words(buffer, (uint64_t)to_read / 4, &total, &minimum, &maximum);
        offset += (uint64_t)to_read;
        remaining -= (uint64_t)to_read;
    }

    free(buffer);
    worker->sum_lo = (uint64_t)total;
    worker->sum_hi = (uint64_t)(total >> 64);
    worker->min_value = minimum;
    worker->max_value = maximum;
    worker->error_code = 0;
    return NULL;
}

static size_t choose_buffer_size(int workers) {
    uint64_t size = TARGET_TOTAL_BUFFER / (uint64_t)workers;
    if (size > MAX_BUFFER_PER_WORKER) {
        size = MAX_BUFFER_PER_WORKER;
    }
    if (size < MIN_BUFFER_PER_WORKER) {
        size = MIN_BUFFER_PER_WORKER;
    }
    size &= ~3ULL;
    return (size_t)size;
}

static int run_workers(int fd, uint64_t total_bytes, int worker_count, Worker **workers_out) {
    Worker *workers = NULL;
    pthread_t *threads = NULL;
    uint64_t total_values = total_bytes / 4;
    uint64_t base_values = total_values / (uint64_t)worker_count;
    uint64_t extra_values = total_values % (uint64_t)worker_count;
    uint64_t start_value = 0;
    size_t buffer_size = choose_buffer_size(worker_count);
    int created = 0;
    int error_code = 0;

    workers = (Worker *)calloc((size_t)worker_count, sizeof(Worker));
    if (workers == NULL) {
        return ENOMEM;
    }

    threads = (pthread_t *)calloc((size_t)worker_count, sizeof(pthread_t));
    if (threads == NULL) {
        free(workers);
        return ENOMEM;
    }

    for (int i = 0; i < worker_count; i++) {
        uint64_t values = base_values + ((uint64_t)i < extra_values ? 1ULL : 0ULL);
        workers[i].fd = fd;
        workers[i].start_byte = start_value * 4;
        workers[i].byte_count = values * 4;
        workers[i].buffer_size = workers[i].byte_count < (uint64_t)buffer_size
            ? (size_t)workers[i].byte_count
            : buffer_size;
        workers[i].min_value = UINT32_MAX;
        workers[i].max_value = 0;
        workers[i].error_code = 0;
        start_value += values;

        if (worker_count == 1) {
            worker_main(&workers[i]);
            created = 0;
            break;
        }

        int rc = pthread_create(&threads[i], NULL, worker_main, &workers[i]);
        if (rc != 0) {
            error_code = rc;
            break;
        }
        created++;
    }

    for (int i = 0; i < created; i++) {
        int rc = pthread_join(threads[i], NULL);
        if (rc != 0 && error_code == 0) {
            error_code = rc;
        }
    }

    free(threads);

    if (error_code == 0) {
        for (int i = 0; i < worker_count; i++) {
            if (workers[i].error_code != 0) {
                error_code = workers[i].error_code;
                break;
            }
        }
    }

    if (error_code != 0) {
        free(workers);
        return error_code;
    }

    *workers_out = workers;
    return 0;
}

static int get_default_workers(void) {
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    if (count < 1) {
        return 1;
    }
    if (count > MAX_WORKERS) {
        return MAX_WORKERS;
    }
    return (int)count;
}

static int sanitize_workers(int requested_workers, uint64_t total_values) {
    int workers = requested_workers > 0 ? requested_workers : get_default_workers();

    if (workers > MAX_WORKERS) {
        workers = MAX_WORKERS;
    }
    if ((uint64_t)workers > total_values) {
        workers = (int)total_values;
    }
    if (workers < 1) {
        workers = 1;
    }

    return workers;
}

static PyObject *build_result_list(Worker *workers, int worker_count) {
    PyObject *list = PyList_New(worker_count);
    if (list == NULL) {
        return NULL;
    }

    for (int i = 0; i < worker_count; i++) {
        PyObject *item = Py_BuildValue(
            "(KKII)",
            (unsigned long long)workers[i].sum_hi,
            (unsigned long long)workers[i].sum_lo,
            (unsigned int)workers[i].min_value,
            (unsigned int)workers[i].max_value
        );
        if (item == NULL) {
            Py_DECREF(list);
            return NULL;
        }
        PyList_SET_ITEM(list, i, item);
    }

    return list;
}

static PyObject *calc_fast_calculate(PyObject *self, PyObject *args) {
    (void)self;

    const char *path_arg = NULL;
    char *path = NULL;
    Py_ssize_t path_len = 0;
    int requested_workers = 0;
    int fd = -1;
    struct stat st;
    uint64_t total_bytes;
    uint64_t total_values;
    int worker_count;
    Worker *workers = NULL;
    int rc = 0;
    PyObject *result = NULL;

    if (!PyArg_ParseTuple(args, "y#|i", &path_arg, &path_len, &requested_workers)) {
        return NULL;
    }

    if (path_len <= 0 || memchr(path_arg, '\0', (size_t)path_len) != NULL) {
        PyErr_SetString(PyExc_ValueError, "invalid path");
        return NULL;
    }

    path = (char *)malloc((size_t)path_len + 1);
    if (path == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    memcpy(path, path_arg, (size_t)path_len);
    path[path_len] = '\0';

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        PyErr_SetFromErrnoWithFilename(PyExc_OSError, path);
        free(path);
        return NULL;
    }

    if (fstat(fd, &st) != 0) {
        PyErr_SetFromErrnoWithFilename(PyExc_OSError, path);
        close(fd);
        free(path);
        return NULL;
    }

    if (!S_ISREG(st.st_mode)) {
        PyErr_SetString(PyExc_ValueError, "input path must be a regular file");
        close(fd);
        free(path);
        return NULL;
    }

    if (st.st_size == 0) {
        PyErr_SetString(PyExc_ValueError, "input file is empty");
        close(fd);
        free(path);
        return NULL;
    }

    if ((st.st_size & 3) != 0) {
        PyErr_SetString(PyExc_ValueError, "input file size must be a multiple of 4 bytes");
        close(fd);
        free(path);
        return NULL;
    }

    total_bytes = (uint64_t)st.st_size;
    total_values = total_bytes / 4;
    worker_count = sanitize_workers(requested_workers, total_values);

#if defined(POSIX_FADV_SEQUENTIAL)
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif

    Py_BEGIN_ALLOW_THREADS
    int try_workers = worker_count;
    while (try_workers >= 1) {
        rc = run_workers(fd, total_bytes, try_workers, &workers);
        if (rc == 0) {
            worker_count = try_workers;
            break;
        }
        if (rc != EAGAIN && rc != ENOMEM) {
            break;
        }
        if (try_workers == 1) {
            break;
        }
        try_workers = (try_workers + 1) / 2;
    }
    Py_END_ALLOW_THREADS

    close(fd);
    free(path);

    if (rc != 0) {
        errno = rc;
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }

    result = build_result_list(workers, worker_count);
    free(workers);
    return result;
}

static PyMethodDef CalcFastMethods[] = {
    {"calculate", calc_fast_calculate, METH_VARARGS, "Calculate sum/min/max for big-endian uint32 file."},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef calc_fast_module = {
    PyModuleDef_HEAD_INIT,
    "calc_fast",
    NULL,
    -1,
    CalcFastMethods
};

PyMODINIT_FUNC PyInit_calc_fast(void) {
    return PyModule_Create(&calc_fast_module);
}
