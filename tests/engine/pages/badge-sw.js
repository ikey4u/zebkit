self.addEventListener('message', async (event) => {
  try {
    await self.navigator.setAppBadge(2);
    await self.navigator.clearAppBadge();
    await new Promise(resolve => setTimeout(resolve, 150));
    event.source.postMessage('sw-badge-ok');
  } catch (err) {
    event.source.postMessage('sw-badge-err:' + String(err));
  }
});
