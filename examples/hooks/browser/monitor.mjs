// Runs in the browser host. Do not put page data or connection secrets in the log.
export default function monitor(view) {
  zebkit.log('monitor.attached');
  view.on('load', event => zebkit.log('monitor.load', {event}));
}
