"""Helpers for reviewed, commit-pinned SONiC registry publications."""

import ast
import base64
import hashlib
import io
import json
import subprocess
import time
import urllib.error
import urllib.request


REGISTRY = "sonic-net/sonic-bazel-registry"
MAX_ARCHIVE_BYTES = 256 * 1024 * 1024


class PublicationPending(Exception):
    pass


def require(condition, message):
    if not condition:
        raise ValueError(message)


def run(*args, cwd=None):
    return subprocess.check_output(args, cwd=cwd, text=True).strip()


def git(directory, *args):
    return run("git", "-C", str(directory), *args)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def integrity(data):
    return "sha256-" + base64.b64encode(hashlib.sha256(data).digest()).decode()


def json_bytes(document):
    return (json.dumps(document, indent=2) + "\n").encode()


def read_file(path):
    require(path.is_file() and not path.is_symlink(), "Expected regular file: " + str(path))
    return path.read_bytes()


def module_version(text, module, replacement=None):
    try:
        return _module_version(text, module, replacement)
    except (SyntaxError, ValueError, TypeError) as error:
        raise ValueError("Invalid MODULE.bazel: expected one module(name=..., version=...) "
                         "declaration with string literals for " + module) from error


def _module_version(text, module, replacement):
    matches = []
    for node in ast.parse(text).body:
        if not (isinstance(node, ast.Expr) and isinstance(node.value, ast.Call)
                and isinstance(node.value.func, ast.Name) and node.value.func.id == "module"):
            continue
        keywords = {item.arg: item.value for item in node.value.keywords}
        if "name" in keywords and ast.literal_eval(keywords["name"]) == module:
            require("version" in keywords, "Missing module version")
            matches.append(keywords["version"])
    require(len(matches) == 1, "Expected one module declaration for " + module)
    node = matches[0]
    version = ast.literal_eval(node)
    require(isinstance(version, str), "Expected a string module version")
    if replacement is None:
        return version
    lines = text.encode().splitlines(keepends=True)
    start = sum(map(len, lines[:node.lineno - 1])) + node.col_offset
    end = sum(map(len, lines[:node.end_lineno - 1])) + node.end_col_offset
    return (text.encode()[:start] + json.dumps(replacement).encode() + text.encode()[end:]).decode()


def clone(repository, branch, destination):
    run("git", "clone", "--quiet", "--depth=1", "--single-branch", "--branch", branch,
        "https://github.com/" + repository + ".git", str(destination))


class HTTPSOnlyHandler(urllib.request.BaseHandler):
    """Reject non-HTTPS requests and redirects before protocol handlers run."""

    def default_open(self, request):
        require(request.type == "https", "Archive downloads require HTTPS")


def download_archive(source):
    opener = urllib.request.build_opener(HTTPSOnlyHandler())
    attempt = 0
    while True:
        try:
            request = urllib.request.Request(source["url"], headers={"User-Agent": "sonic-registry-publisher"})
            with opener.open(request, timeout=120) as response:
                require(response.getcode() == 200, "Source archive download failed")
                output = io.BytesIO()
                digest = hashlib.sha256()
                while True:
                    chunk = response.read(min(1024 * 1024, MAX_ARCHIVE_BYTES - output.tell() + 1))
                    if not chunk:
                        break
                    require(output.tell() + len(chunk) <= MAX_ARCHIVE_BYTES,
                            "Source archive exceeds the download size limit")
                    digest.update(chunk)
                    output.write(chunk)
                data = output.getvalue()
            if source.get("integrity"):
                require("sha256-" + base64.b64encode(digest.digest()).decode() == source["integrity"],
                        "Source archive integrity mismatch")
            return data
        except (urllib.error.URLError, TimeoutError) as error:
            if isinstance(error, urllib.error.HTTPError) and 400 <= error.code < 500 and error.code != 429:
                raise
            if attempt == 2:
                raise
            time.sleep(2 ** attempt)
            attempt += 1
