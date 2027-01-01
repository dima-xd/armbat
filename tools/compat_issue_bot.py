#!/usr/bin/env python3
"""Normalize and deduplicate new Armbat game compatibility issues.

Runs from the GitHub Actions workflow on `issues: [opened]`. Issues that do not
match the game compatibility form are left untouched.
"""

from __future__ import annotations

import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request

API_VERSION = "2022-11-28"
DEFAULT_API_URL = "https://api.github.com"
PER_PAGE = 100
TITLE_LIMIT = 256

STATUS_LABELS = {
    "nothing": "status-nothing",
    "boots": "status-boots",
    "menus": "status-menus",
    "in game": "status-ingame",
    "playable": "status-playable",
}
TEMPLATE_HEADINGS = ("application", "package name", "current status")
HEADING_RE = re.compile(r"^###\s+(.+?)\s*$")


def _one_line(text: str) -> str:
    return " ".join(text.split())


def _section_value(text: str) -> str:
    value = _one_line(text)
    return "" if value == "_No response_" else value


def parse_compatibility_issue(body: str) -> dict[str, str] | None:
    """Return the compatibility form fields, or None for any other issue."""
    sections: dict[str, list[str]] = {}
    current: str | None = None
    normalized = body.replace("\r\n", "\n").replace("\r", "\n")
    for line in normalized.split("\n"):
        match = HEADING_RE.match(line)
        if match:
            heading = match.group(1).strip().casefold()
            if heading in TEMPLATE_HEADINGS and heading in sections:
                # Ignore repeated template headings written inside user text.
                if current is not None:
                    sections[current].append(line)
                continue
            current = heading
            sections.setdefault(current, [])
        elif current is not None:
            sections[current].append(line)
    if any(heading not in sections for heading in TEMPLATE_HEADINGS):
        return None
    values = {heading: _section_value("\n".join(sections[heading])) for heading in TEMPLATE_HEADINGS}
    return {
        "application": values["application"],
        "package": values["package name"],
        "status": values["current status"],
    }


def format_title(package: str, application: str) -> str:
    title = f"{_one_line(package)} - {_one_line(application)}"
    return title[:TITLE_LIMIT]


def status_label(status: str) -> str | None:
    return STATUS_LABELS.get(_one_line(status).casefold())


class GitHubClient:
    def __init__(self, token: str, repository: str, api_url: str = DEFAULT_API_URL):
        self.token = token
        self.repository = repository
        self.api_url = api_url.rstrip("/")

    def _request(self, method: str, path: str, body: dict | None = None,
                 allow_404: bool = False):
        data = None if body is None else json.dumps(body).encode("utf-8")
        request = urllib.request.Request(
            self.api_url + path,
            data=data,
            method=method,
            headers={
                "Accept": "application/vnd.github+json",
                "Authorization": f"Bearer {self.token}",
                "User-Agent": "armbat-compat-issue-bot",
                "X-GitHub-Api-Version": API_VERSION,
                "Content-Type": "application/json",
            },
        )
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                raw = response.read()
                return json.loads(raw) if raw else None
        except urllib.error.HTTPError as exc:
            if allow_404 and exc.code == 404:
                return None
            detail = exc.read().decode("utf-8", "replace")
            raise RuntimeError(f"{method} {path} failed: {exc.code} {detail}") from exc
        except (urllib.error.URLError, OSError) as exc:
            raise RuntimeError(f"{method} {path} failed: {exc}") from exc

    def _issue_path(self, number: int) -> str:
        return f"/repos/{self.repository}/issues/{number}"

    def get_issue(self, number: int) -> dict:
        return self._request("GET", self._issue_path(number))

    def list_open_issues(self) -> list[dict]:
        issues: list[dict] = []
        page = 1
        while True:
            query = f"?state=open&per_page={PER_PAGE}&page={page}"
            batch = self._request("GET", f"/repos/{self.repository}/issues{query}") or []
            issues.extend(batch)
            if len(batch) < PER_PAGE:
                break
            page += 1
        return [issue for issue in issues if "pull_request" not in issue]

    def update_issue(self, number: int, **fields):
        return self._request("PATCH", self._issue_path(number), fields)

    def add_labels(self, number: int, labels: list[str]):
        return self._request("POST", f"{self._issue_path(number)}/labels", {"labels": labels})

    def remove_label(self, number: int, label: str):
        encoded = urllib.parse.quote(label, safe="")
        return self._request("DELETE", f"{self._issue_path(number)}/labels/{encoded}", allow_404=True)

    def create_comment(self, number: int, body: str):
        return self._request("POST", f"{self._issue_path(number)}/comments", {"body": body})


def find_duplicate(client: GitHubClient, number: int, package: str) -> int | None:
    key = package.strip().casefold()
    original: int | None = None
    for other in client.list_open_issues():
        other_number = other.get("number")
        if not isinstance(other_number, int) or other_number >= number:
            continue
        report = parse_compatibility_issue(other.get("body") or "")
        if report is None or report["package"].strip().casefold() != key:
            continue
        if original is None or other_number < original:
            original = other_number
    return original


def process_issue(client: GitHubClient, number: int) -> None:
    issue = client.get_issue(number)
    if issue.get("state") != "open" or "pull_request" in issue:
        return
    report = parse_compatibility_issue(issue.get("body") or "")
    if report is None:
        return
    application = report["application"]
    package = report["package"]
    if not application or not package:
        return

    title = format_title(package, application)
    if issue.get("title") != title:
        client.update_issue(number, title=title)

    current_labels = {label["name"] for label in issue.get("labels", [])}
    desired_status = status_label(report["status"])
    desired_labels = {"comp"}
    if desired_status is not None:
        desired_labels.add(desired_status)
    missing = sorted(desired_labels - current_labels)
    if missing:
        client.add_labels(number, missing)
    if desired_status is not None:
        stale = sorted((current_labels & set(STATUS_LABELS.values())) - {desired_status})
        for label in stale:
            client.remove_label(number, label)

    original = find_duplicate(client, number, package)
    if original is not None:
        safe_package = package.replace("`", "'")
        client.create_comment(
            number,
            f"Duplicate of #{original}: the same package `{safe_package}` is already reported there.",
        )
        client.update_issue(number, state="closed", state_reason="duplicate")


def main(env: dict[str, str] | None = None) -> int:
    env = os.environ if env is None else env
    token = env.get("GITHUB_TOKEN", "")
    repository = env.get("GITHUB_REPOSITORY", "")
    number = env.get("ISSUE_NUMBER", "")
    if not token or not repository or not number:
        print("compat issue bot: GITHUB_TOKEN, GITHUB_REPOSITORY and ISSUE_NUMBER are required",
              file=sys.stderr)
        return 1
    api_url = env.get("GITHUB_API_URL") or DEFAULT_API_URL
    try:
        issue_number = int(number)
        client = GitHubClient(token, repository, api_url)
        process_issue(client, issue_number)
    except (RuntimeError, ValueError) as exc:
        print(f"compat issue bot: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
