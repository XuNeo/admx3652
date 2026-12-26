"""One HTTP/WS server, one SDK owner, bounded read workers, packaged assets only."""
from __future__ import annotations

import asyncio
from concurrent.futures import ThreadPoolExecutor
from contextlib import asynccontextmanager
import functools
import ipaddress
import json
import math
from pathlib import Path
import secrets
import sys
import tempfile

from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse, StreamingResponse
from starlette.background import BackgroundTask
from starlette.staticfiles import StaticFiles

from dvm_sdk.transforms import describe_transforms
from dvm_sdk.rates import SAMPLING_RATES
from .instrument import Conflict, Instrument
from .storage import RecordingStore


MAX_REQUEST = 64 * 1024


def create_app(directory: Path, device=None, baud=921600, token=None, instrument=None):
    directory = directory.expanduser().resolve()
    directory.mkdir(parents=True, exist_ok=True)
    owner = instrument or Instrument(RecordingStore(directory), device, baud)
    reads = ThreadPoolExecutor(max_workers=2, thread_name_prefix='dvm-query')
    slots = asyncio.Semaphore(2)
    analysis_slot = asyncio.Lock()

    @asynccontextmanager
    async def lifespan(app):
        owner.start()
        try:
            yield
        finally:
            await asyncio.to_thread(owner.close)
            reads.shutdown(wait=True, cancel_futures=True)

    app = FastAPI(title='DVM instrument', lifespan=lifespan, docs_url=None, redoc_url=None, openapi_url=None)
    app.state.instrument = owner

    def authenticated(headers, cookies):
        if token is None:
            return True
        authorization = headers.get('authorization', '')
        candidate = authorization[7:] if authorization.startswith('Bearer ') else ''
        return (secrets.compare_digest(candidate.encode(), token.encode()) or
                secrets.compare_digest(cookies.get('dvm_session', '').encode(), token.encode()))

    def same_origin(headers, scheme):
        from urllib.parse import urlsplit
        origin = headers.get('origin')
        if origin:
            try:
                parsed = urlsplit(origin)
            except ValueError:
                return False
            expected = {'ws': 'http', 'wss': 'https'}.get(scheme, scheme)
            return parsed.scheme == expected and parsed.netloc == headers.get('host')
        return True  # Non-browser clients authenticate normally.

    @app.middleware('http')
    async def protection(request: Request, call_next):
        if request.url.path.startswith('/api/'):
            if not same_origin(request.headers, request.url.scheme):
                return JSONResponse({'detail': 'cross-origin control is forbidden'}, status_code=403)
            if request.url.path != '/api/login' and not authenticated(request.headers, request.cookies):
                return JSONResponse({'detail': 'authentication required'}, status_code=401)
            length = request.headers.get('content-length')
            if length and (not length.isdigit() or int(length) > MAX_REQUEST):
                return JSONResponse({'detail': 'request too large'}, status_code=413)
        response = await call_next(request)
        response.headers['X-Content-Type-Options'] = 'nosniff'
        response.headers['Referrer-Policy'] = 'no-referrer'
        response.headers['Cache-Control'] = 'no-store' if request.url.path.startswith('/api/') else 'no-cache'
        response.headers['Content-Security-Policy'] = "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'"
        return response

    @app.exception_handler(ValueError)
    async def invalid(request, exc):
        return JSONResponse({'detail': str(exc)}, status_code=409 if isinstance(exc, Conflict) else 400)

    @app.exception_handler(FileNotFoundError)
    async def missing(request, exc):
        return JSONResponse({'detail': str(exc)}, status_code=404)

    @app.exception_handler(RuntimeError)
    async def conflict(request, exc):
        return JSONResponse({'detail': str(exc)}, status_code=409)

    @app.exception_handler(KeyError)
    async def missing_key(request, exc):
        return JSONResponse({'detail': str(exc)}, status_code=404)

    async def body(request):
        data = bytearray()
        async for chunk in request.stream():
            data.extend(chunk)
            if len(data) > MAX_REQUEST:
                raise HTTPException(413, 'request too large')
        try:
            result = json.loads(data)
        except (ValueError, UnicodeError) as exc:
            raise ValueError('expected JSON object') from exc
        if not isinstance(result, dict):
            raise ValueError('expected JSON object')
        return result

    async def query(func, *args, **kwargs):
        # At most two reads/transform jobs. A timed-out client does not release
        # its slot until the actual worker completes, preventing unbounded work.
        await slots.acquire()
        loop = asyncio.get_running_loop()
        future = loop.run_in_executor(reads, functools.partial(func, *args, **kwargs))
        future.add_done_callback(lambda _: slots.release())
        return await asyncio.shield(future)

    def finite_number(value):
        if type(value) not in (float, int):
            return False
        try:
            return math.isfinite(value)
        except OverflowError:
            return False

    def view_args(data):
        start, end = data.get('start', 0), data.get('end')
        if not all(finite_number(x) for x in (start, end)) or end <= start:
            raise ValueError('finite start < end required')
        channels = data.get('channels', [0, 1])
        if not isinstance(channels, list) or not channels or len(channels) > 12 or any(type(c) is not int or not 0 <= c <= 11 for c in channels):
            raise ValueError('invalid channels')
        pixels = data.get('pixels', 1200)
        if type(pixels) is not int or not 16 <= pixels <= 4096:
            raise ValueError('pixels must be 16 to 4096')
        return dict(start=start, end=end, channels=tuple(dict.fromkeys(channels)),
                    transform=data.get('transform')), pixels

    @app.post('/api/login')
    async def login(request: Request):
        data = await body(request)
        if token and (not isinstance(data.get('token'), str) or not secrets.compare_digest(data['token'].encode(), token.encode())):
            raise HTTPException(401, 'invalid access token')
        response = JSONResponse({'authenticated': True})
        if token:
            response.set_cookie('dvm_session', token, httponly=True, samesite='strict',
                                secure=request.url.scheme == 'https', path='/')
        return response

    @app.get('/api/state')
    async def state():
        return owner.state()

    @app.post('/api/control')
    async def control(request: Request):
        data = await body(request)
        if type(data.get('takeover', False)) is not bool:
            raise ValueError('takeover must be boolean')
        return owner.claim(data.get('client_id'), data.get('takeover', False))

    @app.post('/api/actions')
    async def action(request: Request):
        data = await body(request)
        return await asyncio.to_thread(owner.submit, data, request.headers.get('x-dvm-client'))

    @app.get('/api/jobs/{job_id}')
    async def job(job_id: str):
        return owner.job(job_id)

    @app.post('/api/jobs/{job_id}/stop-after-current')
    async def stop_remaining(job_id: str, request: Request):
        return owner.cancel_remaining(job_id, request.headers.get('x-dvm-client'))

    @app.get('/api/calibration')
    async def calibration():
        return owner.calibration()

    @app.post('/api/calibration')
    async def calibrate(request: Request):
        return await asyncio.to_thread(owner.submit, await body(request), request.headers.get('x-dvm-client'), calibration=True)

    @app.get('/api/rates')
    async def sampling_rates():
        return [{'request_mhz': rate.request_mhz, 'actual_mhz': rate.actual_mhz}
                for rate in SAMPLING_RATES]

    @app.get('/api/extensions')
    async def extensions():
        return await query(describe_transforms)

    @app.get('/api/records')
    async def records():
        return await query(owner.store.list_records)

    @app.get('/api/records/{record_id}')
    async def metadata(record_id: str):
        return await query(owner.store.metadata, record_id)

    @app.post('/api/records/{record_id}/waveform')
    async def waveform(record_id: str, request: Request):
        args, pixels = view_args(await body(request))
        return await query(owner.store.waveform, record_id, pixels=pixels, **args)

    @app.post('/api/records/{record_id}/statistics')
    async def statistics(record_id: str, request: Request):
        args, _ = view_args(await body(request))
        return await query(owner.store.statistics, record_id, **args)

    @app.post('/api/records/{record_id}/stability')
    async def stability(record_id: str, request: Request):
        from .stability import analyze

        args = await body(request)
        if analysis_slot.locked():
            raise HTTPException(409, '已有稳定性分析正在运行，请稍后重试')
        # Keep the slot until the worker finishes, even if the browser leaves.
        async def run_analysis():
            try:
                return await query(analyze, owner.store, record_id, args)
            finally:
                analysis_slot.release()

        await analysis_slot.acquire()
        task = asyncio.create_task(run_analysis())
        try:
            return await asyncio.shield(task)
        except asyncio.CancelledError:
            task.add_done_callback(lambda done: None if done.cancelled() else done.exception())
            raise

    @app.delete('/api/records/{record_id}')
    async def delete(record_id: str, request: Request):
        owner.require_owner(request.headers.get('x-dvm-client'))
        data = await body(request)
        if not isinstance(data.get('request_id'), str):
            raise ValueError('request_id required')
        data.update(action='delete_record', record_id=record_id)
        return await asyncio.to_thread(owner.submit, data, request.headers.get('x-dvm-client'))

    @app.get('/api/records/{record_id}/csv')
    async def csv(record_id: str):
        await query(owner.store.metadata, record_id)
        return StreamingResponse(owner.store.export_csv(record_id), media_type='text/csv',
                                 headers={'Content-Disposition': f'attachment; filename="{record_id}.csv"'})

    @app.get('/api/records/{record_id}/download')
    async def download(record_id: str):
        await query(owner.store.metadata, record_id)
        with tempfile.NamedTemporaryFile(suffix='.sqlite', delete=False) as temp:
            path = Path(temp.name)
        try:
            await query(owner.store.backup, record_id, path)
        except BaseException:
            path.unlink(missing_ok=True)
            raise
        return FileResponse(path, filename=f'{record_id}.sqlite', media_type='application/vnd.sqlite3',
                            background=BackgroundTask(path.unlink, missing_ok=True))

    @app.websocket('/api/live')
    async def live(socket: WebSocket):
        if not authenticated(socket.headers, socket.cookies) or not same_origin(socket.headers, socket.url.scheme):
            await socket.close(code=1008)
            return
        await socket.accept()
        try:
            while True:
                message = await socket.receive()
                if message['type'] == 'websocket.disconnect':
                    return
                text = message.get('text')
                if text is None:
                    await socket.close(code=1003)
                    return
                if len(text.encode()) > MAX_REQUEST:
                    await socket.close(code=1009)
                    return
                try:
                    data = json.loads(text)
                    if not isinstance(data, dict) or data.get('type') != 'view':
                        raise ValueError('expected view request')
                    record = data['record_id']
                    if data.get('follow'):
                        meta = await query(owner.store.metadata, record)
                        end = float(meta.get('display_end', 0)) + 1e-9
                        window = data.get('window_s', 10)
                        if not finite_number(window) or window <= 0:
                            raise ValueError('invalid window_s')
                        data.update(start=max(0, end-window), end=max(end, 1e-9))
                    args, pixels = view_args(data)
                    result = await query(owner.store.waveform, record, pixels=pixels, **args)
                except (ValueError, KeyError, FileNotFoundError, RuntimeError) as exc:
                    result = {'error': str(exc)}
                await asyncio.wait_for(socket.send_json(result), timeout=5)
        except (WebSocketDisconnect, asyncio.TimeoutError):
            return

    assets = Path(__file__).with_name('static')
    if not assets.is_dir():
        development = Path(__file__).resolve().parents[2] / 'frontends' / 'dist'
        if development.is_dir():
            assets = development
    if assets.is_dir():
        app.mount('/', StaticFiles(directory=assets, html=True), name='frontend')
    else:
        @app.get('/')
        async def build_required():
            return JSONResponse({'detail': 'frontend not built; run npm ci && npm run build in frontends/'}, status_code=503)
    return app


def run(device, baud, host, port, directory, *, no_auth=False):
    import uvicorn
    try:
        local = ipaddress.ip_address(host).is_loopback
    except ValueError:
        local = host.lower() == 'localhost'
    token = None if local or no_auth else secrets.token_urlsafe(24)
    print(f'dvmctl: serve: data directory: {directory}', file=sys.stderr)
    if no_auth:
        print('dvmctl: serve: WARNING: authentication disabled (--no-auth); '
              'anyone who can reach this server can access recordings and claim device control; '
              'trusted networks only', file=sys.stderr)
    if token:
        print(f'dvmctl: serve: access token (enter in browser): {token}', file=sys.stderr)
        print('dvmctl: serve: plain HTTP; use a trusted network or TLS reverse proxy', file=sys.stderr)
    app = create_app(directory, device, baud, token)
    uvicorn.run(app, host=host, port=port, workers=1, access_log=False,
                ws_max_size=MAX_REQUEST, ws_max_queue=1)
    return 0
