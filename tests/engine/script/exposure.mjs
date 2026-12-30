import {shareWithAssistant} from '../../../examples/hooks/host/expose.mjs';
import {finish, verify, within} from './helpers.mjs';

const catalog = zebkit.idl.list();
verify(catalog.members.some(m => m.name === 'Navigator.userAgent#get' && m.mixin === 'NavigatorID'),
       'host has the resolved catalog');
const created = [];
zebkit.onViewCreated(view => created.push(view));
const view = new zebkit.View('');
zebkit.onViewCreated(null);
verify(created.length === 1 && created[0] === view, 'observer adopts the same JS view');
const loaded = new Promise(resolve => view.on('load', (event, url) => {
  if (event === 'finished' && url === zebkit.args[0]) resolve();
}));
view.load(zebkit.args[0]);
await within(loaded, 10000, 'initial page');
const policy = JSON.parse(await zebkit.fs.readText(zebkit.args[1]));
policy.origins = [zebkit.args[0].split('/').slice(0, 3).join('/')];
let stop;
const assistant = shareWithAssistant(view, {
  confirmAction: () => false, onStopSharing: fn => { stop = fn; }
}, policy);
verify((await assistant.tools()).length === policy.tools.length, 'host example grants the exact policy');
verify((await assistant.dispatch('page_read')).untrusted, 'host example reads a document');
stop();
verify(await assistant.dispatch('page_read').then(() => false, () => true), 'host example stops sharing');
const grant = view.expose({version:1, profile:'custom', tools:['page_read'], confirm:['page_read']});
verify((await grant.tools())[0].confirm, 'confirmation policy reaches host');
const refused = await grant.dispatch('page_read').catch(error => String(error));
verify(refused.includes('approval'), 'no implicit approval');
grant.onApproval(({name}) => name === 'page_read');
verify((await grant.dispatch('page_read')).untrusted, 'approved read');
verify(grant.restrict([]) && !grant.restrict(['page_read']), 'revoked tools cannot be restored');
grant.revoke();
grant.revoke();
verify(await grant.dispatch('page_read').then(() => false, () => true), 'closed session');
view.close();
finish('host document grants');
