#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/socket.h>
#include <sys/un.h>

static const char *SOCK_PATH = "/run/prudynt/prudynt.sock";

struct buf {
  char *data;
  size_t len;
  size_t cap;
};

static void buf_free(struct buf *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

static bool buf_reserve(struct buf *b, size_t need) {
  if (need <= b->cap)
    return true;
  size_t cap = b->cap ? b->cap : 4096;
  while (cap < need) {
    if (cap > (size_t)-1 / 2)
      return false;
    cap *= 2;
  }
  char *p = realloc(b->data, cap);
  if (!p)
    return false;
  b->data = p;
  b->cap = cap;
  return true;
}

static bool buf_append(struct buf *b, const void *data, size_t len) {
  if (!buf_reserve(b, b->len + len + 1))
    return false;
  if (len > 0)
    memcpy(b->data + b->len, data, len);
  b->len += len;
  b->data[b->len] = '\0';
  return true;
}

static bool buf_push(struct buf *b, char c) {
  return buf_append(b, &c, 1);
}

static bool append_fd(int fd, struct buf *out) {
  char chunk[4096];
  for (;;) {
    ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      return true;
    if (!buf_append(out, chunk, (size_t)n))
      return false;
  }
}

static int connect_sock(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof(sa));
  sa.sun_family = AF_UNIX;
  strncpy(sa.sun_path, SOCK_PATH, sizeof(sa.sun_path) - 1);
  if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  return fd;
}

static bool write_full(int fd, const void *data, size_t len) {
  const char *p = data;
  while (len > 0) {
    ssize_t n = write(fd, p, len);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    p += n;
    len -= (size_t)n;
  }
  return true;
}

static void line_append(char *line, size_t size, size_t *len, const char *fmt,
                        ...) {
  if (*len >= size - 1)
    return;
  va_list ap;
  va_start(ap, fmt);
  int w = vsnprintf(line + *len, size - *len, fmt, ap);
  va_end(ap);
  if (w > 0) {
    *len += (size_t)w;
    if (*len >= size)
      *len = size - 1;
  }
}

// runtime: apply without staging the values for the next persist.
static int cmd_json(int argc, char **argv, bool runtime) {
  struct buf payload = {0};
  if (argc >= 1 && strcmp(argv[0], "-") != 0) {
    if (!buf_append(&payload, argv[0], strlen(argv[0]))) {
      buf_free(&payload);
      return 1;
    }
  } else {
    // read from stdin
    if (!append_fd(STDIN_FILENO, &payload)) {
      buf_free(&payload);
      return 1;
    }
  }

  // trim trailing newlines
  while (payload.len > 0 && (payload.data[payload.len - 1] == '\n' ||
                             payload.data[payload.len - 1] == '\r'))
    payload.len--;
  if (payload.data)
    payload.data[payload.len] = '\0';

  int fd = connect_sock();
  if (fd < 0) {
    fprintf(stderr, "prudyntctl: connect %s failed: %s\n", SOCK_PATH,
            strerror(errno));
    buf_free(&payload);
    return 2;
  }

  // Allow bare JSON body or prefixed with the transport verb. A bare body is
  // read as plain JSON by the server, so the runtime transport always sends
  // its verb: imp-control and microphone pass bodies that start with '{'.
  if (!runtime && payload.len > 0 && payload.data[0] == '{') {
    // write JSON directly
    (void)write_full(fd, payload.data, payload.len);
  } else {
    const char *prefix = runtime ? "RUNTIME " : "JSON ";
    (void)write_full(fd, prefix, strlen(prefix));
    if (payload.len > 0)
      (void)write_full(fd, payload.data, payload.len);
    (void)write_full(fd, "\n", 1);
  }
  // Important: signal EOF on the write side so server stops reading and
  // processes
  shutdown(fd, SHUT_WR);

  struct buf resp = {0};
  bool ok = append_fd(fd, &resp);
  close(fd);
  buf_free(&payload);
  if (!ok) {
    buf_free(&resp);
    return 1;
  }
  if (resp.len > 0)
    (void)write_full(STDOUT_FILENO, resp.data, resp.len);
  buf_free(&resp);
  return 0;
}

static int cmd_mjpeg(int argc, char **argv) {
  int ch = 0, q = -1, fps = 5, w = -1, h = -1;
  const char *boundary = "prudyntmjpegboundary";
  for (int i = 0; i < argc; ++i) {
    if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
      ch = atoi(argv[++i]);
    } else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) {
      q = atoi(argv[++i]);
    } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
      fps = atoi(argv[++i]);
      if (fps < 1)
        fps = 1;
      if (fps > 30)
        fps = 30;
    } else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) {
      w = atoi(argv[++i]);
    } else if (strcmp(argv[i], "-h") == 0 && i + 1 < argc) {
      h = atoi(argv[++i]);
    } else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
      boundary = argv[++i];
    }
  }

  int fd = connect_sock();
  if (fd < 0) {
    fprintf(stderr, "prudyntctl: connect %s failed: %s\n", SOCK_PATH,
            strerror(errno));
    return 2;
  }

  char line[256];
  size_t len = (size_t)snprintf(
      line, sizeof(line), "MJPEG ch=%d f=%d boundary=%s", ch, fps, boundary);
  if (len >= sizeof(line))
    len = sizeof(line) - 1;
  // Optionals
  if (q >= 1 && q <= 100)
    line_append(line, sizeof(line), &len, " q=%d", q);
  if (w > 0)
    line_append(line, sizeof(line), &len, " w=%d", w);
  if (h > 0)
    line_append(line, sizeof(line), &len, " h=%d", h);
  line[len++] = '\n';
  line[len] = '\0';
  (void)write_full(fd, line, len);
  shutdown(fd, SHUT_WR);

  // Pass-through: read everything from server and write to stdout until EOF
  char buf[8192];
  for (;;) {
    ssize_t r = read(fd, buf, sizeof(buf));
    if (r < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (r == 0)
      break;
    if (!write_full(STDOUT_FILENO, buf, (size_t)r))
      break;
  }
  close(fd);
  return 0;
}

static int cmd_snapshot(int argc, char **argv) {
  int ch = 0, q = -1;
  for (int i = 0; i < argc; ++i) {
    if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
      ch = atoi(argv[++i]);
    } else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) {
      q = atoi(argv[++i]);
    }
  }

  int fd = connect_sock();
  if (fd < 0) {
    fprintf(stderr, "prudyntctl: connect %s failed: %s\n", SOCK_PATH,
            strerror(errno));
    return 2;
  }

  char line[128];
  if (q >= 1 && q <= 100)
    snprintf(line, sizeof(line), "SNAPSHOT ch=%d q=%d\n", ch, q);
  else
    snprintf(line, sizeof(line), "SNAPSHOT ch=%d\n", ch);
  (void)write_full(fd, line, strlen(line));
  // Signal EOF on write side so server proceeds
  shutdown(fd, SHUT_WR);

  // Read header: OK <len>\n
  struct buf hdr = {0};
  char c;
  while (read(fd, &c, 1) == 1) {
    if (!buf_push(&hdr, c)) {
      buf_free(&hdr);
      close(fd);
      return 1;
    }
    if (c == '\n')
      break;
  }
  int len = -1;
  if (hdr.len == 0 || sscanf(hdr.data, "OK %d", &len) != 1 || len < 0) {
    // Print whatever we got (likely ERR ...)
    if (hdr.len > 0)
      (void)write_full(STDOUT_FILENO, hdr.data, hdr.len);
    // drain rest just in case
    struct buf rest = {0};
    (void)append_fd(fd, &rest);
    if (rest.len > 0)
      (void)write_full(STDOUT_FILENO, rest.data, rest.len);
    buf_free(&rest);
    buf_free(&hdr);
    close(fd);
    return 1;
  }
  buf_free(&hdr);

  // Stream exactly len bytes to stdout (server now sends clean JPEG starting
  // at SOI)
  char buf[8192];
  int remaining = len;
  while (remaining > 0) {
    size_t want =
        (size_t)remaining < sizeof(buf) ? (size_t)remaining : sizeof(buf);
    ssize_t r = read(fd, buf, want);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (r == 0)
      break;
    if (!write_full(STDOUT_FILENO, buf, (size_t)r))
      break;
    remaining -= (int)r;
  }
  close(fd);
  return remaining == 0 ? 0 : 1;
}

static int cmd_events(void) {
  int fd = connect_sock();
  if (fd < 0) {
    fprintf(stderr, "prudyntctl: connect %s failed: %s\n", SOCK_PATH,
            strerror(errno));
    return 2;
  }
  const char *hello = "EVENTS\n";
  (void)write_full(fd, hello, strlen(hello));
  // Signal EOF on write side so server starts streaming
  shutdown(fd, SHUT_WR);
  // Read and forward until server closes or error
  char buf[4096];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (n == 0)
      break;
    if (!write_full(STDOUT_FILENO, buf, (size_t)n))
      break;
  }
  close(fd);
  return 0;
}

static void usage(const char *prog) {
  fprintf(stderr,
          "Usage:\n"
          "  %s json <json-string>|-     # read stdin with '-'\n"
          "  %s runtime <json-string>|-  # same, not staged for persistence\n"
          "  %s events                   # newline-delimited JSON events\n"
          "  %s snapshot [-c CH] [-q Q]  # writes a single JPEG to stdout\n"
          "  %s mjpeg [-c CH] [-q Q] [-f F] [-w W] [-h H]\n"
          "                              # multipart MJPEG (server-side)\n",
          prog, prog, prog, prog, prog);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    usage(argv[0]);
    return 1;
  }
  const char *cmd = argv[1];
  if (strcmp(cmd, "json") == 0) {
    return cmd_json(argc - 2, argv + 2, false);
  } else if (strcmp(cmd, "runtime") == 0) {
    return cmd_json(argc - 2, argv + 2, true);
  } else if (strcmp(cmd, "snapshot") == 0) {
    return cmd_snapshot(argc - 2, argv + 2);
  } else if (strcmp(cmd, "mjpeg") == 0) {
    return cmd_mjpeg(argc - 2, argv + 2);
  } else if (strcmp(cmd, "events") == 0) {
    return cmd_events();
  } else {
    usage(argv[0]);
    return 1;
  }
}
