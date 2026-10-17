"""Check local administration without creating web sessions or changing passkeys."""
import json
from contextlib import contextmanager
import os
from pathlib import Path
import sqlite3
import stat
import subprocess
import tempfile
import unittest


class TrainingAdminCliTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.binary = os.environ['NAIM_CONTROLLER_TEST_BINARY']
        self.database = self.root / 'controller.sqlite'
        self.run_cli('init-db')
        with self.connection() as database:
            database.executemany('INSERT INTO users(username,role,password_hash) VALUES (?,?,?)',
                                 [('owner','admin','test-only'),('operator','user','test-only')])

    @contextmanager
    def connection(self):
        database = sqlite3.connect(self.database)
        try:
            yield database
            database.commit()
        finally:
            database.close()

    def tearDown(self):
        self.temp.cleanup()

    def run_cli(self, *arguments, success=True):
        process = subprocess.run([self.binary,*arguments,'--db',str(self.database)],capture_output=True,text=True)
        self.assertEqual(process.returncode == 0, success, process.stdout + process.stderr)
        return process

    def test_invite_uses_private_file_and_normal_registration_record(self):
        target = self.root / 'invite.json'
        process = self.run_cli('issue-registration-invite','--name','owner','--output',str(target))
        value = json.loads(target.read_text())
        self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o600)
        self.assertNotIn(value['token'], process.stdout + process.stderr)
        with self.connection() as database:
            self.assertEqual(database.execute('SELECT used_at FROM registration_invites WHERE token=?',(value['token'],)).fetchone(),('',))
            self.assertEqual(database.execute('SELECT count(*) FROM auth_sessions').fetchone()[0],0)
        self.run_cli('issue-registration-invite','--name','owner','--output',str(target),success=False)
        with self.connection() as database:
            self.assertEqual(database.execute("SELECT count(*) FROM registration_invites WHERE revoked_at=''").fetchone()[0],1)

    def test_invite_rejects_non_admin_and_unbounded_expiry(self):
        for name, seconds in [('operator','900'),('owner','1'),('owner','3601')]:
            self.run_cli('issue-registration-invite','--name',name,'--output',str(self.root/'bad.json'),'--expires-in',seconds,success=False)

    def test_training_role_is_reversible_and_cannot_change_admin(self):
        self.run_cli('grant-training-operator','--name','operator')
        with self.connection() as database:
            self.assertEqual(database.execute("SELECT role FROM users WHERE username='operator'").fetchone()[0],'training_operator')
        self.run_cli('revoke-training-operator','--name','operator')
        self.run_cli('grant-training-operator','--name','owner',success=False)
        self.run_cli('grant-training-operator','--name','missing',success=False)
        with self.connection() as database:
            self.assertEqual(database.execute("SELECT role FROM users WHERE username='operator'").fetchone()[0],'user')
            self.assertEqual(database.execute("SELECT role FROM users WHERE username='owner'").fetchone()[0],'admin')
            self.assertEqual(database.execute('SELECT count(*) FROM auth_audit_events').fetchone()[0],2)

    def test_executor_registration_checks_manifest_and_replaces_same_id(self):
        from sys import path
        path.insert(0,str(Path(__file__).resolve().parents[1]/'runtime/training'))
        from executors.search_manifest import build
        manifest = build('example.invalid/runtime@sha256:'+'a'*64)
        target = self.root/'executor.json';target.write_text(json.dumps(manifest))
        self.run_cli('register-training-executor','--manifest',str(target))
        manifest['version']='2';target.write_text(json.dumps(manifest))
        self.run_cli('register-training-executor','--manifest',str(target))
        with self.connection() as database:
            registry=json.loads(database.execute("SELECT setting_value FROM controller_settings WHERE setting_key='training.executors.v1'").fetchone()[0])
            self.assertEqual(len(registry),1);self.assertEqual(registry[0]['version'],'2')
        manifest['image']='example.invalid/runtime:latest';target.write_text(json.dumps(manifest))
        self.run_cli('register-training-executor','--manifest',str(target),success=False)


if __name__ == '__main__': unittest.main()
