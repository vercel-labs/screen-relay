import { RelayError, encodeAuth, parseMessage, socketTarget, CLOSE_BUSY, CLOSE_TAKEN, type Message } from '../protocol/index.js';

/** The engine origin, token, and limits a WebSocket session connects with. */
export interface SocketEndpoint { base: URL; token?: string; timeout: number; signal?: AbortSignal; ca?: string; certificate?: string; connect?: string }

/** Opens an NSL1 WebSocket on an engine path after rejecting options that Node's WebSocket cannot apply. */
export function openSocket(endpoint: SocketEndpoint, path: string, label: 'Control' | 'Audio'): WebSocket {
  if (endpoint.ca || endpoint.certificate || endpoint.connect) throw new RelayError('invalid_option', `${label} connections do not support ca, certificate, or connect options.`);
  if (endpoint.signal?.aborted) throw new RelayError('canceled', `${label} connection canceled.`);
  if (typeof WebSocket === 'undefined') throw new RelayError('unsupported_platform', `${label} sessions require Node 22 or newer`);
  const { url, protocols } = socketTarget(endpoint.base, path);
  const socket = new WebSocket(url, protocols);
  socket.binaryType = 'arraybuffer';
  if (endpoint.token) {
    socket.addEventListener('open', () => {
      try { socket.send(Buffer.from(encodeAuth(endpoint.token!))); } catch {}
    }, { once: true });
  }
  return socket;
}

export function decodeMessage(data: unknown): Message {
  if (!(data instanceof ArrayBuffer)) throw new Error('Non-binary message');
  return parseMessage(data);
}

/** Maps a WebSocket close code to the error that ends the session. */
export function closeError(code: number, label: 'Control' | 'Audio', reason?: string): RelayError {
  if (code === CLOSE_TAKEN) return new RelayError('control_taken', 'A viewer took control of the desktop.', { hint: 'Wait for the viewer to release control, then connect again.' });
  if (code === CLOSE_BUSY) return new RelayError('busy', 'Another controller holds control of the desktop.', { hint: 'Wait for it to release control, then connect again.' });
  if (code === 1008 && reason === 'forbidden') return new RelayError('forbidden', 'The engine rejected the connection origin or scope.');
  if (code === 1008 && (reason === 'unauthorized' || reason === 'grant ended' || reason === 'token rotated')) {
    return new RelayError('unauthorized', reason === 'grant ended' ? 'The viewer link expired or was revoked.' : 'The engine rejected the token.');
  }
  return new RelayError('disconnected', `${label} connection closed`);
}
