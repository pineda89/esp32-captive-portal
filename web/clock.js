fetch('/clock', {
  method: 'POST',
  body: new URLSearchParams({ utc: String(Math.floor(Date.now() / 1000)) })
}).catch(() => {});
