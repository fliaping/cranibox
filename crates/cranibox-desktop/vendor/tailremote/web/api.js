import { localizeError, localizeUnexpectedResponse } from './i18n.js';

export function resolveUrl(path) {
  return path.startsWith('/') ? path.slice(1) : path;
}

export async function api(path, method = 'GET', body) {
  if (method === 'GET' && path === '/api/status' && body === undefined && window.__trInitialStatus) {
    const initial = window.__trInitialStatus;
    window.__trInitialStatus = null;
    return initial;
  }
  let response;
  if (method === 'GET' && path === '/api/status' && body === undefined && window.__trStatusFetch) {
    const prefetched = window.__trStatusFetch;
    window.__trStatusFetch = null;
    response = await prefetched;
  } else {
    response = await fetch(resolveUrl(path), {
      method,
      cache: 'no-store',
      headers: body === undefined ? {} : { 'Content-Type': 'application/json' },
      body: body === undefined ? undefined : JSON.stringify(body),
    });
  }
  const text = await response.text();
  let data;
  try {
    data = text ? JSON.parse(text) : {};
  } catch {
    throw new Error(localizeUnexpectedResponse(response.status));
  }
  if (!response.ok) {
    const error = new Error(localizeError(data.error, data.code, response.status));
    error.status = response.status;
    error.code = data.code;
    error.authRequired = Boolean(data.authRequired);
    throw error;
  }
  return data;
}
