"""A user sign-in that names no site or drive addresses the user's own OneDrive
(as duckdb-gdrive's "no DRIVE_ID means My Drive"), against a REAL tenant.

Needs the delegated test user of test_delegated.py (SHAREPOINT_DELEGATED_CLIENT_ID
and SHAREPOINT_USER_REFRESH_TOKEN, see scripts/delegated_login.py) with a
OneDrive; without them it skips. The app-only cases need the app credentials.
"""

from __future__ import annotations

import os
import time
import uuid

import pytest
import requests

from helpers.graph import Graph
from tests.test_delegated import _require_delegated

pytestmark = pytest.mark.live

ROOT = "sharepoint-e2e-personal"


class UserGraph(Graph):
    """The harness's "other client", signed in as the test user: it looks into
    the user's OneDrive and cleans it up."""

    def token(self) -> str:
        if self._token and time.time() < self._expires - 60:
            return self._token
        r = requests.post(
            f"https://login.microsoftonline.com/{self.tenant}/oauth2/v2.0/token",
            data={"client_id": self.client_id, "grant_type": "refresh_token", "refresh_token": self.client_secret,
                  "scope": "https://graph.microsoft.com/Files.ReadWrite.All offline_access"},
            timeout=60)
        # Not raise_for_status(): nothing of the request belongs in a report.
        assert r.status_code == 200, f"refreshing the test user's token failed (HTTP {r.status_code})"
        body = r.json()
        self._token = body["access_token"]
        self._expires = time.time() + int(body.get("expires_in", 3600))
        return self._token


@pytest.fixture
def mine():
    """(the user's Graph client, a scratch folder in their OneDrive)."""
    _require_delegated()
    user = UserGraph(os.environ["SHAREPOINT_TENANT_ID"], os.environ["SHAREPOINT_DELEGATED_CLIENT_ID"],
                     os.environ["SHAREPOINT_USER_REFRESH_TOKEN"], "")
    user.drive_id = user.get("/me/drive?$select=id")["id"]
    folder = f"{ROOT}/run-{uuid.uuid4().hex[:12]}"
    if user.stat(ROOT) is None:
        user.mkdir(ROOT)
    user.mkdir(folder)
    try:
        yield user, folder
    finally:
        try:
            user.delete(folder, permanent=False)
        except Exception as e:  # teardown must not mask a test failure
            print(f"WARNING: could not clean up {folder}: {type(e).__name__}")


# getenv(): the SQL text never holds the refresh token. No DRIVE_ID, no site.
USER_SECRET = (
    "CREATE OR REPLACE SECRET sp_me (TYPE sharepoint, PROVIDER device_code, "
    "TENANT_ID getenv('SHAREPOINT_TENANT_ID'), CLIENT_ID getenv('SHAREPOINT_DELEGATED_CLIENT_ID'), "
    "REFRESH_TOKEN getenv('SHAREPOINT_USER_REFRESH_TOKEN'));")


def test_own_onedrive_is_the_default_drive(mine, sql):
    user, folder = mine
    base = f"sharepoint://{folder}"

    sql(USER_SECRET
        + f"SELECT write_blob('{base}/a.csv', 'n\n1\n2'::BLOB);"
        + f"COPY (SELECT range AS n FROM range(100)) TO '{base}/b.parquet' (FORMAT parquet);")
    # The other client sees both in the user's OneDrive.
    assert user.stat(f"{folder}/a.csv") is not None
    assert user.stat(f"{folder}/b.parquet") is not None

    out = sql(USER_SECRET + f"SELECT count(*) FROM glob('{base}/*');")
    assert out.splitlines()[-1] == "2"
    out = sql(USER_SECRET + f"SELECT sum(n) FROM read_csv('{base}/a.csv');")
    assert out.splitlines()[-1] == "3"
    out = sql(USER_SECRET + f"SELECT sum(n) FROM '{base}/b.parquet';")
    assert out.splitlines()[-1] == str(sum(range(100)))

    out = sql(USER_SECRET
              + f"COPY (SELECT 7 AS n) TO '{base}/b.parquet' (FORMAT parquet);"
              + f"SELECT sum(n) FROM '{base}/b.parquet';")
    assert out.splitlines()[-1] == "7"

    out = sql(USER_SECRET + f"SELECT remove_file('{base}/a.csv');")
    assert out.splitlines()[-1] == "true"
    assert user.stat(f"{folder}/a.csv") is None


def test_a_users_access_token_alone_reaches_their_onedrive(mine, sql, isolated_home):
    user, folder = mine
    user.upload(f"{folder}/t.csv", b"n\n5\n")
    isolated_home["SP_TEST_ACCESS_TOKEN"] = user.token()
    out = sql("CREATE SECRET sp_tok (TYPE sharepoint, PROVIDER config, ACCESS_TOKEN getenv('SP_TEST_ACCESS_TOKEN'));"
              f"SELECT sum(n) FROM read_csv('sharepoint://{folder}/t.csv');")
    assert out.splitlines()[-1] == "5"


def test_a_list_is_not_looked_for_in_the_users_onedrive(sql):
    """Lists hang off a site: with none configured the user is asked for one."""
    _require_delegated()
    out = sql(USER_SECRET + "SELECT * FROM read_sharepoint_list('Orders');", expect_error=True)
    assert "name the site" in out


def test_an_app_only_secret_has_no_own_drive(graph, sql):
    out = sql("CREATE SECRET sp_app (TYPE sharepoint, PROVIDER client_credentials, "
              "TENANT_ID getenv('SHAREPOINT_TENANT_ID'), CLIENT_ID getenv('SHAREPOINT_CLIENT_ID'), "
              "CLIENT_SECRET getenv('SHAREPOINT_CLIENT_SECRET'));"
              "SELECT file_size('sharepoint://anything.txt');", expect_error=True)
    assert "no signed-in user" in out


def test_an_app_only_access_token_says_why_there_is_no_own_drive(graph, sql, isolated_home):
    isolated_home["SP_TEST_ACCESS_TOKEN"] = graph.token()
    out = sql("CREATE SECRET sp_tok (TYPE sharepoint, PROVIDER config, ACCESS_TOKEN getenv('SP_TEST_ACCESS_TOKEN'));"
              "SELECT file_size('sharepoint://anything.txt');", expect_error=True)
    assert "your own OneDrive" in out
    assert "app-only ACCESS_TOKEN has no user" in out
