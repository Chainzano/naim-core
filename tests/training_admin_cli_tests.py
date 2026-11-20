"""Check local administration without creating web sessions or changing passkeys."""
import hashlib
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
            database.executemany('INSERT INTO users(username,role) VALUES (?,?)',
                                 [('owner','admin'),('operator','user')])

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
        self.assertTrue(value['token'].startswith('naim_inv_'))
        self.assertNotIn(value['token'], process.stdout + process.stderr)
        token_hash = hashlib.sha256(value['token'].encode()).hexdigest()
        with self.connection() as database:
            self.assertEqual(database.execute('SELECT used_at FROM registration_invites WHERE token_hash=?',(token_hash,)).fetchone(),('',))
            self.assertIsNone(database.execute('SELECT id FROM registration_invites WHERE token_hash=?',(value['token'],)).fetchone())
            self.assertEqual(database.execute('SELECT count(*) FROM auth_sessions').fetchone()[0],0)
        self.run_cli('issue-registration-invite','--name','owner','--output',str(target),success=False)
        with self.connection() as database:
            self.assertEqual(database.execute("SELECT count(*) FROM registration_invites WHERE revoked_at=''").fetchone()[0],1)

    def test_access_key_secret_goes_only_to_private_file(self):
        secret = self.root / 'deployer.secret'
        process = self.run_cli('access-key', 'issue', '--name', 'deployer', '--scopes',
                               'controller:read,planes:write', '--secret-file', str(secret))
        token = secret.read_text().strip()
        self.assertTrue(token.startswith('naim_key_'))
        self.assertEqual(stat.S_IMODE(secret.stat().st_mode), 0o600)
        self.assertNotIn(token, process.stdout + process.stderr)
        metadata = json.loads(process.stdout)
        self.assertEqual(metadata['scopes'], ['controller:read', 'planes:write'])
        self.assertNotIn('token_hash', metadata)
        with self.connection() as database:
            stored = database.execute('SELECT token_hash FROM service_accounts WHERE name=?',
                                      ('deployer',)).fetchone()[0]
        self.assertEqual(stored, hashlib.sha256(token.encode()).hexdigest())
        listed = self.run_cli('access-key', 'list').stdout
        self.assertEqual([item['name'] for item in json.loads(listed)], ['deployer'])
        self.assertNotIn(token, listed)
        self.assertNotIn(stored, listed)
        self.run_cli('access-key', 'issue', '--name', 'other', '--scopes', 'controller:read',
                     '--secret-file', str(secret), success=False)
        rejected = self.root / 'rejected.secret'
        self.run_cli('access-key', 'issue', '--name', 'bad', '--scopes', 'root:all',
                     '--secret-file', str(rejected), success=False)
        self.assertFalse(rejected.exists())
        self.run_cli('access-key', 'revoke', '--name', 'deployer')
        self.assertEqual(json.loads(self.run_cli('access-key', 'list').stdout), [])
        self.run_cli('access-key', 'rotate', '--name', 'deployer', success=False)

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

    def test_controller_link_identity_approval_and_revocation(self):
        local = json.loads(self.run_cli('training-controller-identity').stdout)
        self.assertEqual(local, json.loads(self.run_cli('training-controller-identity').stdout))
        self.assertEqual(set(local), {'protocol', 'public_key_base64', 'fingerprint'})
        remote_db = self.root / 'remote.sqlite'
        remote_process = subprocess.run([self.binary, 'training-controller-identity', '--db', str(remote_db)],
                                        capture_output=True, text=True, check=True)
        remote = json.loads(remote_process.stdout)
        self.assertNotEqual(local['fingerprint'], remote['fingerprint'])
        approval = {'identity': remote, 'name': 'Device check controller', 'endpoint': 'https://example.invalid/naim',
                    'policy': {'send_checks': True, 'receive_checks': False, 'max_gpu_ms': 60000, 'max_gpus': 1,
                               'nodes': ['gpu01'], 'runtimes': [{'action': 'evaluate', 'platform': 'linux/arm64',
                                 'executor': 'speech', 'operation': 'evaluate', 'image': 'example.invalid/runtime@sha256:' + 'a'*64}]}}
        path = self.root / 'approval.json'; path.write_text(json.dumps(approval))
        self.run_cli('approve-training-controller', '--manifest', str(path), '--name', 'operator', success=False)
        self.run_cli('approve-training-controller', '--manifest', str(path), '--name', 'owner')
        peers = json.loads(self.run_cli('list-training-controllers').stdout)
        self.assertEqual(len(peers), 1); self.assertTrue(peers[0]['active'])
        self.run_cli('revoke-training-controller', '--fingerprint', remote['fingerprint'], '--name', 'operator', success=False)
        self.run_cli('revoke-training-controller', '--fingerprint', remote['fingerprint'], '--name', 'owner')
        self.assertFalse(json.loads(self.run_cli('list-training-controllers').stdout)[0]['active'])
        with self.connection() as database:
            self.assertEqual(database.execute('SELECT actor, action FROM training_controller_link_audit ORDER BY id').fetchall(),
                             [('owner', 'approve'), ('owner', 'revoke')])
            self.assertEqual(database.execute('SELECT count(*) FROM auth_sessions').fetchone()[0], 0)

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
