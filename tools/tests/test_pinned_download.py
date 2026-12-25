"""Exercise the shared pinned-source downloader against an isolated HTTP server."""
import contextlib
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import io
from pathlib import Path
import socket
import ssl
import sys
import tempfile
import threading
import unittest
from unittest import mock
import urllib.error
import urllib.request

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import pinned_download  # noqa: E402

PAYLOAD = b'isolated pinned source fixture; never compiled\n'
DIGEST = hashlib.sha256(PAYLOAD).hexdigest()


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append(self.path)
        replies = self.server.replies[self.path]
        status, body, headers, length = replies.pop(0) if len(replies) > 1 else replies[0]
        self.send_response(status)
        for key, value in headers.items():
            self.send_header(key, value)
        self.send_header('Content-Length', str(len(body) if length is None else length))
        self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def reply(status, body=b'unavailable', headers=None, length=None):
    return status, body, headers or {}, length


class PinnedDownload(unittest.TestCase):
    def setUp(self):
        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.server.requests = []
        self.server.replies = {}
        self.thread = threading.Thread(target=lambda: self.server.serve_forever(poll_interval=0.01), daemon=True)
        self.thread.start()
        self.addCleanup(self.close)
        self.sleep = self.enterContext(mock.patch.object(pinned_download.time, 'sleep'))
        self.enterContext(contextlib.redirect_stderr(io.StringIO()))

    def close(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)

    def url(self, path):
        return f'http://127.0.0.1:{self.server.server_port}{path}'

    def serve(self, path, *replies):
        self.server.replies[path] = list(replies)
        return self.url(path)

    def delays(self):
        return [call.args[0] for call in self.sleep.call_args_list]

    def assertBackoff(self, count):
        delays = self.delays()
        self.assertEqual(len(delays), count)
        for delay, base in zip(delays, pinned_download.BACKOFF):
            self.assertGreaterEqual(delay, base)
            self.assertLessEqual(delay, base * (1 + pinned_download.JITTER))

    def test_success_needs_one_request_and_no_wait(self):
        url = self.serve('/ok', reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertEqual(self.server.requests, ['/ok'])
        self.sleep.assert_not_called()

    def test_backend_max_conn_503_is_retried_with_exponential_backoff(self):
        url = self.serve('/busy', reply(503, b'Backend.max_conn reached'), reply(503), reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertEqual(len(self.server.requests), 3)
        self.assertBackoff(2)

    def test_every_transient_status_is_retried(self):
        for status in sorted(pinned_download.TRANSIENT_HTTP):
            with self.subTest(status=status):
                url = self.serve(f'/transient-{status}', reply(status), reply(200, PAYLOAD))
                self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
                self.assertEqual(self.server.requests.count(f'/transient-{status}'), 2)

    def test_retries_are_bounded_and_raise_the_last_error(self):
        url = self.serve('/down', reply(503))
        with self.assertRaises(urllib.error.HTTPError) as caught:
            pinned_download.fetch(url, timeout=5)
        self.assertEqual(caught.exception.code, 503)
        self.assertEqual(len(self.server.requests), len(pinned_download.BACKOFF) + 1)
        self.assertBackoff(len(pinned_download.BACKOFF))

    def test_missing_and_permanent_errors_are_never_retried(self):
        for status in (400, 401, 403, 404, 410, 501):
            with self.subTest(status=status):
                url = self.serve(f'/final-{status}', reply(status), reply(200, PAYLOAD))
                with self.assertRaises(urllib.error.HTTPError) as caught:
                    pinned_download.fetch(url, timeout=5)
                self.assertEqual(caught.exception.code, status)
                self.assertEqual(self.server.requests.count(f'/final-{status}'), 1)
        self.sleep.assert_not_called()

    def test_other_5xx_falls_through_to_the_next_mirror(self):
        for status in (501, 505, 520, 522, 599):
            with self.subTest(status=status):
                odd = self.serve(f'/odd-{status}', reply(status), reply(200, b'never asked again'))
                good = self.serve(f'/good-{status}', reply(200, PAYLOAD))
                self.assertEqual(pinned_download.fetch([odd, good], timeout=5), PAYLOAD)
                self.assertEqual(self.server.requests[-2:], [f'/odd-{status}', f'/good-{status}'])
        self.sleep.assert_not_called()

    def test_other_5xx_mirror_is_dropped_while_a_busy_one_is_retried(self):
        busy = self.serve('/busy-first', reply(503), reply(200, PAYLOAD))
        odd = self.serve('/odd-second', reply(501))
        self.assertEqual(pinned_download.fetch([busy, odd], timeout=5), PAYLOAD)
        self.assertEqual(self.server.requests, ['/busy-first', '/odd-second', '/busy-first'])
        self.assertBackoff(1)

    def test_other_5xx_on_the_last_mirror_is_final(self):
        missing = self.serve('/gone', reply(404))
        odd = self.serve('/odd-last', reply(505), reply(200, PAYLOAD))
        with self.assertRaises(urllib.error.HTTPError) as caught:
            pinned_download.fetch([missing, odd], timeout=5)
        self.assertEqual(caught.exception.code, 505)
        self.assertEqual(self.server.requests, ['/gone', '/odd-last'])
        self.sleep.assert_not_called()

    def test_wait_budget_cuts_retry_after_and_fails_with_label_and_last_error(self):
        url = self.serve('/outage', reply(503, b'Backend.max_conn reached', headers={'Retry-After': '60'}))
        with self.assertRaises(pinned_download.DownloadFailed) as caught:
            pinned_download.fetch(url, timeout=5, label='outage.jar')
        delays = self.delays()
        self.assertEqual(delays, [60.0, pinned_download.WAIT_BUDGET - 60.0])
        self.assertEqual(sum(delays), pinned_download.WAIT_BUDGET)
        self.assertEqual(len(self.server.requests), 3)
        message = str(caught.exception)
        self.assertIn('outage.jar', message)
        self.assertIn('HTTP Error 503', message)
        self.assertIsInstance(caught.exception.__cause__, urllib.error.HTTPError)

    def test_wait_budget_bounds_backoff_too(self):
        url = self.serve('/slow-outage', reply(502))
        with mock.patch.object(pinned_download, 'BACKOFF', (40, 40, 40, 40)), \
                mock.patch.object(pinned_download, 'JITTER', 0):
            with self.assertRaisesRegex(pinned_download.DownloadFailed, 'slow-outage.*HTTP Error 502'):
                pinned_download.fetch(url, timeout=5)
        self.assertEqual(self.delays(), [40, 40, 10])
        self.assertEqual(len(self.server.requests), 4)

    def test_default_backoff_stays_within_the_budget(self):
        url = self.serve('/flaky', reply(500))
        with mock.patch.object(pinned_download.random, 'uniform', side_effect=lambda low, high: high):
            with self.assertRaises(urllib.error.HTTPError):
                pinned_download.fetch(url, timeout=5)
        self.assertEqual(self.delays(), [2.5, 5.0, 10.0, 20.0])
        self.assertLess(sum(self.delays()), pinned_download.WAIT_BUDGET)

    def test_retry_after_seconds_is_respected_and_capped(self):
        url = self.serve('/later', reply(429, headers={'Retry-After': '7'}), reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertEqual(self.delays(), [7.0])
        self.sleep.reset_mock()
        url = self.serve('/much-later', reply(503, headers={'Retry-After': '3600'}), reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertEqual(self.delays(), [float(pinned_download.MAX_RETRY_AFTER)])

    def test_retry_after_http_date_and_garbage(self):
        with mock.patch.object(pinned_download.time, 'time', return_value=1_000_000_000.0):
            url = self.serve('/dated', reply(503, headers={'Retry-After': 'Sun, 09 Sep 2001 01:46:50 GMT'}),
                             reply(200, PAYLOAD))
            self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertEqual(self.delays(), [10.0])
        self.sleep.reset_mock()
        url = self.serve('/garbage', reply(503, headers={'Retry-After': 'soon'}), reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertBackoff(1)

    def test_network_failures_and_timeouts_are_retried(self):
        real = urllib.request.urlopen
        url = self.serve('/net', reply(200, PAYLOAD))
        for error in (urllib.error.URLError(ConnectionResetError('reset')), TimeoutError('timed out'),
                      ConnectionRefusedError('refused')):
            with self.subTest(error=type(error).__name__):
                calls = []

                def transport(target, timeout):
                    calls.append(target)
                    if len(calls) == 1:
                        raise error
                    return real(target, timeout=timeout)

                with mock.patch.object(urllib.request, 'urlopen', side_effect=transport):
                    self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
                self.assertEqual(calls, [url, url])

    def transport_failure(self, error, urls, answer=PAYLOAD):
        calls = []

        def transport(target, timeout):
            calls.append(target)
            if len(calls) == 1:
                raise error
            response = mock.MagicMock()
            response.__enter__.return_value.read.return_value = answer
            return response

        with mock.patch.object(urllib.request, 'urlopen', side_effect=transport):
            return pinned_download.fetch(urls, timeout=5), calls

    def test_permanent_connection_failures_are_not_retried(self):
        certificate = urllib.error.URLError(ssl.SSLCertVerificationError(1, 'certificate verify failed'))
        unknown = urllib.error.URLError(socket.gaierror(socket.EAI_NONAME, 'Name or service not known'))
        for error in (certificate, unknown):
            with self.subTest(reason=type(error.reason).__name__):
                with self.assertRaises(urllib.error.URLError) as caught:
                    self.transport_failure(error, 'https://pinned.invalid/a')
                self.assertIs(caught.exception, error)
                self.sleep.assert_not_called()
                result, calls = self.transport_failure(error, ['https://one.invalid/a', 'https://two.invalid/a'])
                self.assertEqual(result, PAYLOAD)
                self.assertEqual(calls, ['https://one.invalid/a', 'https://two.invalid/a'])
                self.sleep.assert_not_called()

    def test_temporary_name_resolution_failure_is_retried(self):
        error = urllib.error.URLError(socket.gaierror(socket.EAI_AGAIN, 'Temporary failure in name resolution'))
        result, calls = self.transport_failure(error, 'https://pinned.invalid/a')
        self.assertEqual(result, PAYLOAD)
        self.assertEqual(calls, ['https://pinned.invalid/a'] * 2)
        self.assertBackoff(1)

    def test_partial_body_is_discarded_before_retry(self):
        url = self.serve('/short', reply(200, PAYLOAD[:8], length=len(PAYLOAD)), reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch(url, timeout=5), PAYLOAD)
        self.assertEqual(len(self.server.requests), 2)

    def test_missing_mirror_leaves_the_round_and_busy_mirror_is_retried(self):
        missing = self.serve('/missing', reply(404))
        busy = self.serve('/busy-mirror', reply(503), reply(200, PAYLOAD))
        self.assertEqual(pinned_download.fetch([missing, busy], timeout=5, label='fixture'), PAYLOAD)
        self.assertEqual(self.server.requests, ['/missing', '/busy-mirror', '/busy-mirror'])
        self.assertBackoff(1)

    def test_all_mirrors_missing_is_final(self):
        first = self.serve('/gone-1', reply(404))
        second = self.serve('/gone-2', reply(404))
        with self.assertRaises(urllib.error.HTTPError) as caught:
            pinned_download.fetch([first, second], timeout=5)
        self.assertEqual(caught.exception.code, 404)
        self.assertEqual(self.server.requests, ['/gone-1', '/gone-2'])
        self.sleep.assert_not_called()


class StdioScanningSources(unittest.TestCase):
    """The mingw-w64 parser fetch retries busy frontends but never wrong bytes."""

    def setUp(self):
        spec = importlib.util.spec_from_file_location('stdio_scanning', TOOLS / 'test_stdio_scanning.py')
        self.module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.module)
        self.enterContext(mock.patch.dict(self.module.PARSER_HASHES, {'mingw_sformat.c': DIGEST}, clear=True))
        self.sleep = self.enterContext(mock.patch.object(pinned_download.time, 'sleep'))
        self.enterContext(contextlib.redirect_stderr(io.StringIO()))
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def transport(self, *answers):
        calls = []

        def answer(url, timeout):
            calls.append(url)
            body = answers[min(len(calls), len(answers)) - 1]
            if isinstance(body, int):
                raise urllib.error.HTTPError(url, body, 'busy', {}, io.BytesIO(b''))
            response = mock.MagicMock()
            response.__enter__.return_value.read.return_value = body
            return response

        self.enterContext(mock.patch.object(urllib.request, 'urlopen', side_effect=answer))
        return calls

    def test_busy_raw_githubusercontent_is_retried_then_verified(self):
        calls = self.transport(503, PAYLOAD)
        source = self.module.parser_sources(self.folder, None)
        self.assertEqual((source / 'mingw_sformat.c').read_bytes(), PAYLOAD)
        self.assertEqual(len(calls), 2)
        self.assertTrue(calls[0].startswith('https://raw.githubusercontent.com/mingw-w64/mingw-w64/'))

    def test_wrong_content_is_rejected_without_retry(self):
        calls = self.transport(b'different bytes')
        with self.assertRaisesRegex(ValueError, 'pinned MinGW parser source differs'):
            self.module.parser_sources(self.folder, None)
        self.assertEqual(len(calls), 1)
        self.sleep.assert_not_called()


if __name__ == '__main__':
    unittest.main()
