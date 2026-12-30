"""Grant one confirmed draft action without granting browser controls."""
import zebkit

from paired import paired_client


def draft_client(view, adapter, confirm, save_draft):
    """Pass trusted application callbacks and use the result as a context manager."""
    def save(title):
        draft_id = save_draft(title)
        return {"draft_id": draft_id}

    def approve(name, args):
        return (name == "app.save_draft" and isinstance(args.get("title"), str)
                and confirm(args["title"]))

    command = zebkit.AppCommand({"title": str}, {"draft_id": str}, save)
    policy = {"version": 1, "profile": "custom", "tools": [], "callsPerSecond": 2}
    return paired_client(view, policy, adapter, approve, commands={"app.save_draft": command})
