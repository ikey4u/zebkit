// Launch twice with the same user data root and origin, using the sandboxed
// Windows host. The second launch must find data written by the first.
import {finish, loaded, verify, within} from './helpers.mjs';

const [url, phase] = zebkit.args;
const options = {storage: {mode: 'persistent', name: 'account-a'}};
const account = new zebkit.Context(options);
let busy = false;
try { new zebkit.Context(options); } catch (error) { busy = error.message.includes('busy:'); }
verify(busy, 'a second writer is refused');

const view = new zebkit.View('', {context: account});
const ready = loaded(view);
view.load(url);
await within(ready, 20000, 'account page load');

async function storage(write) {
  const db = await new Promise((resolve, reject) => {
    const open = indexedDB.open('account', 1);
    open.onupgradeneeded = () => open.result.createObjectStore('data');
    open.onsuccess = () => resolve(open.result);
    open.onerror = () => reject(open.error);
  });
  const tx = db.transaction('data', write ? 'readwrite' : 'readonly');
  const store = tx.objectStore('data');
  if (write) {
    document.cookie = 'account=a; Max-Age=3600; Path=/';
    localStorage.account = 'a';
    store.put('a', 'account');
  }
  const read = store.get('account');
  await new Promise((resolve, reject) => {
    tx.oncomplete = resolve;
    tx.onabort = () => reject(tx.error);
  });
  db.close();
  return [document.cookie, localStorage.account, read.result];
}
const data = await within(view.evaluate(`(${storage})(${phase === 'write'})`), 20000, 'account storage');
verify(data[0] === 'account=a', phase + ' persistent cookie', data);
verify(data[1] === 'a', phase + ' localStorage', data);
verify(data[2] === 'a', phase + ' IndexedDB', data);
await within(account.closeAsync(), 20000, 'account release');
finish('sandboxed persistent account ' + phase);
zebkit.quit();
