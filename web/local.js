// The derived JS calls these two functions at its existing network bridges.
// These functions never fabricate a response or change a message payload.
(() => {
  'use strict';
  if (window.__worldLocal) throw new Error('World local adapter already installed');
  const local = new URL(window.location.href);
  if (!['http:', 'https:'].includes(local.protocol) || !local.host) {
    throw new Error('World local adapter requires an HTTP(S) origin');
  }
  // Apply before the frozen runtime reads its tutorial state.
  window.localStorage?.setItem('florrio_tutorial', 'complete');
  const log = [];
  let pendingDiscovery,
    attempts = 0;
  function discoveryStatus(value) {
    const status = window.document?.getElementById('local-network-status');
    if (!status) return;
    status.textContent = value;
    status.hidden = !value;
  }
  function observe(event) {
    const item = Object.freeze({ time: performance.now(), ...event });
    if (log.length < 2048) log.push(item);
    window.__worldObserve?.(item);
  }
  function http(value) {
    const url = new URL(value, local);
    let route;
    if (url.origin === 'https://api.n.m28.io') {
      if (
        /^\/endpoint\/(?:florrio-map-[0-9]-green|latency)\/findEach\/$/.test(url.pathname) ||
        /^\/server\/[a-zA-Z0-9_-]{1,64}\/?$/.test(url.pathname)
      ) {
        route = '/world/discovery' + url.pathname + url.search;
      }
    }
    const result = route ? new URL(route, local).href : value;
    if (route && !route.includes('/endpoint/latency/')) {
      attempts = pendingDiscovery === route ? attempts + 1 : 1;
      pendingDiscovery = route;
      if (attempts >= 2) discoveryStatus('Local world connection unavailable. Retrying discovery…');
    }
    observe({ kind: 'http', original: value, mapped: result });
    return result;
  }
  function socket(value) {
    const url = new URL(value);
    let id;
    if (
      ['ws:', 'wss:'].includes(url.protocol) &&
      url.pathname === '/' &&
      !url.search &&
      !url.hash &&
      !url.username &&
      !url.password &&
      (!url.port || url.port === '443')
    ) {
      const match = /^([a-zA-Z0-9_-]{1,64})\.s\.m28n\.net$/.exec(url.hostname);
      if (match) id = match[1];
      // The native discovery response supplies ipv4; current f3991 adds :443.
      // This address belongs only to our map-0 fixture, never an official IP.
      if (url.protocol === 'ws:' && url.hostname === '127.0.0.1' && url.port === '443')
        id = 'world-map-0';
    }
    if (!id) {
      observe({ kind: 'socket-rejected', original: value });
      throw new Error(`Unsupported World socket URL: ${url.hostname}`);
    }
    const mapped = new URL('/world/socket/' + encodeURIComponent(id), local);
    if (id !== 'world-latency') {
      pendingDiscovery = undefined;
      attempts = 0;
      discoveryStatus('');
    }
    mapped.protocol = local.protocol === 'https:' ? 'wss:' : 'ws:';
    observe({ kind: 'socket', original: value, mapped: mapped.href });
    return mapped.href;
  }
  Object.defineProperty(window, '__worldNetworkLog', { value: log });
  Object.defineProperty(window, '__worldLocal', { value: Object.freeze({ http, socket }) });
})();
