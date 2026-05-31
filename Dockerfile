FROM python:3.14-slim

WORKDIR /app

COPY calc_data.py calc_fast.c ./

ARG EXTRA_CFLAGS="-march=native"

RUN set -eux; \
    apt-get update; \
    apt-get install -y --no-install-recommends gcc libc6-dev; \
    EXT_SUFFIX="$(python3-config --extension-suffix)"; \
    gcc -O3 -flto ${EXTRA_CFLAGS} -fPIC -shared -std=c11 -D_GNU_SOURCE \
        $(python3-config --includes) \
        calc_fast.c -o "calc_fast${EXT_SUFFIX}" -pthread; \
    apt-get purge -y --auto-remove gcc libc6-dev; \
    rm -rf /var/lib/apt/lists/*

ENTRYPOINT ["python3", "calc_data.py"]
