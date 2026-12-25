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
import socket
import ssl
import sys
import time
import urllib.error
import urllib.request

# HTTP answers that mean "try again later".  Only these are retried.
TRANSIENT_HTTP = frozenset((429, 500, 502, 503, 504))
# Waits between rounds: the first try plus four retries.  Backoff alone sleeps
# 30 to 37.5 s in all; a Retry-After can lengthen a wait, within WAIT_BUDGET.
BACKOFF = (2, 4, 8, 16)
# Each wait grows by up to this fraction so parallel jobs do not retry in step.
JITTER = 0.25
# A server's Retry-After is honored up to this many seconds per wait.
MAX_RETRY_AFTER = 60
# Total seconds one fetch() may sleep across all of its retries.  Each wait is
# cut to what is left, and fetch() gives up once nothing is left, so a sustained
# outage fails the step within minutes instead of running into the job timeout.
WAIT_BUDGET = 90
# Failures of the connection itself, including a body cut short mid-read.
TRANSPORT_ERRORS = (urllib.error.URLError, TimeoutError, ConnectionError,
                    http.client.IncompleteRead, http.client.BadStatusLine)


class DownloadFailed(RuntimeError):
    """Every retry the wait budget allowed has failed."""


def mirror_miss(error: urllib.error.HTTPError) -> bool:
    """An HTTP answer that only this frontend gives: try another mirror, never this one again.

    A 404 (one frontend may lack the file) and any 5xx that is not transient
    (501, 505, 52x and the like) both qualify, as they did before retries.
    """
    return error.code == 404 or (500 <= error.code < 600 and error.code not in TRANSIENT_HTTP)


def permanent_transport(error: BaseException) -> bool:
    """A connection failure that asking again cannot fix: a rejected certificate or an unknown host."""
    reason = getattr(error, 'reason', None) if isinstance(error, urllib.error.URLError) else error
    if isinstance(reason, ssl.SSLCertVerificationError):
        return True
    if isinstance(reason, socket.gaierror):
        unknown = {getattr(socket, name) for name in ('EAI_NONAME', 'EAI_NODATA') if hasattr(socket, name)}
        return reason.errno in unknown
    return False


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
    Each round tries every remaining mirror once.  HTTP 429/500/502/503/504,
    timeouts, resets, truncated bodies and other connection failures keep the
    mirror for the next round.  A 404, any other 5xx, a rejected certificate
    or an unknown host removes only that mirror; when it is the last one left,
    that error is raised at once.  Other HTTP errors (4xx) are raised at once.
    Rounds are limited to len(BACKOFF) + 1 and their waits to WAIT_BUDGET
    seconds in all; after the last round the last error is raised unchanged,
    and when the budget runs out first DownloadFailed names the label and the
    last error.  Partial bodies are discarded.
    """
    candidates = [urls] if isinstance(urls, str) else list(urls)
    if not candidates:
        raise ValueError('no download URL given')
    name = label or candidates[0].rsplit('/', 1)[-1]
    attempts = len(BACKOFF) + 1
    waited = 0.0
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
                if error.code in TRANSIENT_HTTP:
                    wait = max(wait, retry_after(error))
                elif mirror_miss(error) and len(candidates) > 1:
                    candidates.remove(url)
                else:
                    raise
                failure = error
            except TRANSPORT_ERRORS as error:
                print(f'{name}: {type(error).__name__} from {url}: {error}', file=sys.stderr, flush=True)
                if permanent_transport(error):
                    if len(candidates) == 1:
                        raise
                    candidates.remove(url)
                failure = error
        if attempt == attempts:
            raise failure
        left = WAIT_BUDGET - waited
        if left <= 0:
            raise DownloadFailed(f'{name}: gave up after {waited:.0f}s of retry waits '
                                 f'(budget {WAIT_BUDGET}s); last error: {failure}') from failure
        backoff = BACKOFF[attempt - 1]
        delay = min(max(backoff + random.uniform(0, backoff * JITTER), wait), left)
        print(f'{name}: attempt {attempt}/{attempts} failed; retrying in {delay:.1f}s',
              file=sys.stderr, flush=True)
        time.sleep(delay)
        # A wait cut to what was left spends the whole budget; float sums may not.
        waited = WAIT_BUDGET if delay >= left else waited + delay
    raise AssertionError('unreachable')
