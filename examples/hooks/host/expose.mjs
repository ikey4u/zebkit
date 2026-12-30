// The host supplies its own trusted approval UI and policy.
export function shareWithAssistant(view, ui, policy) {
  const session = view.expose(policy);
  session.onApproval(request => ui.confirmAction(request));
  ui.onStopSharing(() => session.revoke());
  return session;
}
