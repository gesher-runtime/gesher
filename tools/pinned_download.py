"""Bounded retries for pinned source downloads in host contract scripts.

Hosted runners share a few source frontends (raw.githubusercontent.com,
android.googlesource.com, Maven Central), and those frontends sometimes answer
with short-lived 429/5xx errors such as "503 Backend.max_conn reached".  This
helper asks the same immutable URL again with exponential backoff, and only
for transport failures.  It returns raw bytes and never checks content: every
caller keeps verifying the pinned SHA-256 after the download, so a retry can
never accept bytes that differ from the reviewed pin, and a hash mismatch is
never retried.
"""
from __future__ import annotations

import email.utils
import http.client
import random
import sys
import time
import urllib.error
import urllib.request

# HTTP answers that mean "try again later"; anything else (404 included) is final.
TRANSIENT_HTTP = frozenset((429, 500, 502, 503, 504))
# Waits between attempts: the first try plus four retries, about 30 s at most.
BACKOFF = (2, 4, 8, 16)
# Each wait grows by up to this fraction so parallel jobs do not retry in step.
JITTER = 0.25
# A server's Retry-After is honored up to this many seconds.
MAX_RETRY_AFTER = 60
# Failures of the connection itself, including a body cut short mid-read.
TRANSPORT_ERRORS = (urllib.error.URLError, TimeoutError, ConnectionError,
                    http.client.IncompleteRead, http.client.BadStatusLine)


def retry_after(error: urllib.error.HTTPError) -> float:
    """Seconds the server asked to wait, capped; 0 when absent or unreadable."""
    value = (error.headers.get('Retry-After') if error.headers is not None else None) or ''
    value = value.strip()
    if not value:
        return 0.0
    if value.isdigit():
        seconds = float(value)
    else:
        try:
            when = email.utils.parsedate_to_datetime(value)
        except (TypeError, ValueError, IndexError):
            return 0.0
        if when is None:
            return 0.0
        seconds = when.timestamp() - time.time()
    return max(0.0, min(seconds, MAX_RETRY_AFTER))


def fetch(urls, *, timeout: float, label: str | None = None) -> bytes:
    """Return the body of the first URL that answers, retrying transient failures.

    ``urls`` is one URL or a list of mirrors that serve the same pinned bytes.
    Each round tries every remaining mirror once.  A 404 removes only that
    mirror (one frontend may lack the file); with a single URL it is final.
    Other non-transient HTTP errors are raised at once.  When every round
    fails, the last error is raised unchanged.  Partial bodies are discarded.
    """
    candidates = [urls] if isinstance(urls, str) else list(urls)
    if not candidates:
        raise ValueError('no download URL given')
    name = label or candidates[0].rsplit('/', 1)[-1]
    attempts = len(BACKOFF) + 1
    for attempt in range(1, attempts + 1):
        failure = None
        wait = 0.0
        for url in list(candidates):
            try:
                with urllib.request.urlopen(url, timeout=timeout) as response:
                    return response.read()
            except urllib.error.HTTPError as error:
                print(f'{name}: HTTP {error.code} from {url}', file=sys.stderr, flush=True)
                error.close()
                if error.code == 404 and len(candidates) > 1:
                    candidates.remove(url)
                elif error.code in TRANSIENT_HTTP:
                    wait = max(wait, retry_after(error))
                else:
                    raise
                failure = error
            except TRANSPORT_ERRORS as error:
                print(f'{name}: {type(error).__name__} from {url}: {error}', file=sys.stderr, flush=True)
                failure = error
        if not candidates or attempt == attempts:
            raise failure
        backoff = BACKOFF[attempt - 1]
        delay = max(backoff + random.uniform(0, backoff * JITTER), wait)
        print(f'{name}: attempt {attempt}/{attempts} failed; retrying in {delay:.1f}s',
              file=sys.stderr, flush=True)
        time.sleep(delay)
    raise AssertionError('unreachable')
