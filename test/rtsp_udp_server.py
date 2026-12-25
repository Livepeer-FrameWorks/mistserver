"""An RTSP server for tests that refuses to send over TCP, so that its reader switches to UDP."""
import socket
import threading


def serve_udp_only(family, address, base, server_port, tracks=1):
    """Serves tracks from address, naming base as the base URL and server_port as the port of every
    track's RTCP. Returns the listening socket, and the list of the requests that it answered: the
    method, the last part of the URL and the transport that was asked for."""
    server = socket.socket(family, socket.SOCK_STREAM)
    server.bind((address, 0))
    server.listen(4)
    requests = []
    sdp = 'v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=a\r\nt=0 0\r\n' + ''.join(
        'm=audio 0 RTP/AVP 0\r\na=rtpmap:0 PCMU/8000/1\r\na=control:track%d\r\n' % n for n in range(1, tracks + 1))

    def session(connection):
        pending = b''
        while True:
            while b'\r\n\r\n' not in pending:
                data = connection.recv(4096)
                if not data:
                    return
                pending += data
            head, pending = pending.split(b'\r\n\r\n', 1)
            lines = head.decode().split('\r\n')
            headers = dict(line.split(': ', 1) for line in lines[1:])
            method, url = lines[0].split()[:2]
            transport = headers.get('Transport', '')
            requests.append((method, url.rsplit('/', 1)[-1], 'TCP' if 'TCP' in transport else 'UDP' if transport else ''))
            status, extra, body = '200 OK', '', ''
            if method == 'DESCRIBE':
                extra, body = 'Content-Base: %s\r\nContent-Type: application/sdp\r\n' % base, sdp
            elif method == 'SETUP' and 'TCP' in transport:
                status = '461 Unsupported Transport'
            elif method == 'SETUP':
                extra = 'Session: 1\r\nTransport: %s;server_port=%d-%d\r\n' % (transport, server_port - 1, server_port)
            connection.sendall(('RTSP/1.0 %s\r\nCSeq: %s\r\n%sContent-Length: %d\r\n\r\n%s' % (
                status, headers['CSeq'], extra, len(body), body)).encode())

    def guarded(connection):
        with connection:
            try:
                session(connection)
            except OSError:
                pass

    def accept():
        while True:
            try:
                connection = server.accept()[0]
            except OSError:
                return
            threading.Thread(target=guarded, args=(connection,), daemon=True).start()
    threading.Thread(target=accept, daemon=True).start()
    return server, requests
