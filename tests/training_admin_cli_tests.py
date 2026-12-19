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
        self.assertEqual([event[:4] for event in self.audit_events(access_keys=True)],
                         [(event, 'success', None, 'local-cli')
                          for event in ('access_key.issue', 'access_key.revoke')])

    def test_plane_service_token_goes_only_to_private_file(self):
        with self.connection() as database:
            database.execute("INSERT INTO planes(name,shared_disk_name,state) VALUES ('plane-a','a','running')")
        secret = self.root / 'service.secret'
        command = ('plane-service-token', 'issue', '--plane', 'plane-a', '--name', 'sampleapp')
        process = self.run_cli(*command, '--secret-file', str(secret))
        token = secret.read_text().strip()
        self.assertEqual(stat.S_IMODE(secret.stat().st_mode), 0o600)
        self.assertNotIn(token, process.stdout + process.stderr)
        self.run_cli('plane-service-token', 'revoke', '--plane', 'plane-a', '--name', 'sampleapp')
        absent = self.run_cli('plane-service-token', 'revoke', '--plane', 'plane-a', '--name', 'sampleapp')
        self.assertEqual(json.loads(absent.stdout)['status'], 'absent')
        with self.connection() as database:
            events = database.execute('SELECT event_type,remote_addr,detail_json FROM auth_audit_events').fetchall()
        self.assertEqual([event[:2] for event in events],
                         [('plane_service_token.issue', 'local-cli'), ('plane_service_token.revoke', 'local-cli')])
        self.assertNotIn(token, str(events))
        # A token that is not saved leaves no file.
        with self.connection() as database:
            database.execute("CREATE TRIGGER no_audit BEFORE INSERT ON auth_audit_events "
                             "BEGIN SELECT RAISE(ABORT, 'no audit'); END")
        lost = self.root / 'lost.secret'
        self.run_cli(*command, '--secret-file', str(lost), success=False)
        self.assertFalse(lost.exists())

    def add_conversation(self, session, plane, owner, user=None, archive=''):
        content = json.dumps({'content': 'PRIVATE-CONVERSATION-TEXT'})
        with self.connection() as database:
            database.execute('PRAGMA foreign_keys=ON')
            database.execute('INSERT INTO interaction_sessions(session_id,plane_name,owner_kind,owner_user_id,archive_path) '
                             'VALUES (?,?,?,?,?)', (session, plane, owner, user, archive))
            database.executemany('INSERT INTO interaction_messages(session_id,seq,role,kind,content_json) VALUES (?,?,?,?,?)',
                                 [(session, number, 'user', 'user', content) for number in range(3)])
            database.execute('INSERT INTO interaction_summaries(session_id,summary_json) VALUES (?,?)', (session, content))
            if archive:
                database.execute('INSERT INTO interaction_archives(session_id,plane_name,owner_kind,owner_user_id,archive_path) '
                                 'VALUES (?,?,?,?,?)', (session, plane, owner, user, archive))

    def conversation_rows(self):
        tables = ('interaction_sessions', 'interaction_messages', 'interaction_summaries', 'interaction_archives')
        with self.connection() as database:
            return {table: database.execute(f'SELECT * FROM {table} ORDER BY 1,2').fetchall() for table in tables}

    def audit_events(self, access_keys=False):
        # The commands of access keys write their own events.
        with self.connection() as database:
            events = database.execute('SELECT event_type,outcome,actor_user_id,remote_addr,detail_json '
                                      'FROM auth_audit_events ORDER BY id').fetchall()
        return [event for event in events if event[0].startswith('access_key.') == access_keys]

    def test_service_conversations_removal(self):
        with self.connection() as database:
            database.executemany("INSERT INTO planes(name,shared_disk_name,state) VALUES (?,?,'running')",
                                 [('plane-a', 'a'), ('plane-b', 'b')])
            user = database.execute("SELECT id FROM users WHERE username='operator'").fetchone()[0]
        accounts = {}
        for name in ('old', 'active'):
            issued = self.run_cli('access-key', 'issue', '--name', name, '--plane', 'plane-a', '--scopes',
                                  'plane:access', '--secret-file', str(self.root / name))
            accounts[name] = json.loads(issued.stdout)['id']
        self.run_cli('access-key', 'revoke', '--name', 'old')
        account, owner = accounts['old'], 'service_account:' + accounts['old']

        folder = self.root / 'interaction-archives' / 'plane-a'
        folder.mkdir(parents=True)
        files = {name: folder / f'{name}.json.zst' for name in ('archived', 'unrecorded', 'active-key')}
        for file in files.values():
            file.write_bytes(b'archive')
        self.add_conversation('archived', 'plane-a', owner, archive=str(files['archived']))
        self.add_conversation('unrecorded', 'plane-a', owner)
        self.add_conversation('absent-file', 'plane-a', owner, archive=str(folder / 'absent-file.json.zst'))
        before_others = self.conversation_rows()
        self.add_conversation('other-plane', 'plane-b', owner)
        self.add_conversation('active-key', 'plane-a', 'service_account:' + accounts['active'],
                              archive=str(files['active-key']))
        self.add_conversation('subject', 'plane-a', f'external_subject:{account}:hash')
        self.add_conversation('secured', 'plane-a', 'secured_connection:' + account)
        self.add_conversation('user', 'plane-a', 'user', user)
        before = self.conversation_rows()
        expected_after = {table: [row for row in rows if row not in before_others[table]]
                          for table, rows in before.items()}

        target = ('--plane', 'plane-a', '--service-account', account)
        delete = ('service-conversations', 'delete', *target, '--expected-sessions')
        shown = self.run_cli('service-conversations', 'show', *target)
        counts = {'sessions': 3, 'messages': 9, 'summaries': 3, 'archives': 2}
        identity = {'plane': 'plane-a', 'service_account_id': account}
        self.assertEqual(json.loads(shown.stdout), {**identity, **counts, 'service_account_name': 'old',
                                                    'service_account_revoked': True})

        for arguments in [
                ('service-conversations',), ('service-conversations', 'purge', *target),
                ('service-conversations', 'show', '--plane', 'plane-a'),
                ('service-conversations', 'show', '--service-account', account),
                ('service-conversations', 'show', '--plane', 'missing', '--service-account', account),
                ('service-conversations', 'delete', '--plane', 'plane-a', '--service-account', 'old',
                 '--expected-sessions', '3'),
                ('service-conversations', 'delete', '--plane', 'plane-a', '--service-account', 'sa-%',
                 '--expected-sessions', '3'),
                ('service-conversations', 'delete', *target), (*delete,),
                *((*delete, value) for value in ('0', '-3', '+3', '3x', '3.0', ' 3', '', '2', '4',
                                                 '99999999999999999999'))]:
            with self.subTest(arguments=arguments):
                self.run_cli(*arguments, success=False)
                self.assertEqual(self.conversation_rows(), before)
                self.assertTrue(all(file.exists() for file in files.values()))

        # An unsafe database path stops the removal before a file or record changes.
        outside = self.root / 'archived.json.zst'
        outside.write_bytes(b'outside')
        with self.connection() as database:
            database.execute('UPDATE interaction_archives SET archive_path=? WHERE session_id=?',
                             (str(outside), 'archived'))
        unsafe = self.conversation_rows()
        refused = self.run_cli(*delete, '3', success=False)
        self.assertIn('unsafe archive path', refused.stderr)
        self.assertEqual(self.conversation_rows(), unsafe)
        self.assertTrue(outside.exists() and all(file.exists() for file in files.values()))
        with self.connection() as database:
            database.execute('UPDATE interaction_archives SET archive_path=? WHERE session_id=?',
                             (str(files['archived']), 'archived'))

        # A failed file removal keeps the records. Root can remove the file also in a read-only folder.
        if os.geteuid() != 0:
            folder.chmod(0o500)
            try:
                self.run_cli(*delete, '3', success=False)
            finally:
                folder.chmod(0o700)
            self.assertEqual(self.conversation_rows(), before)
            self.assertTrue(files['archived'].exists())
        self.assertEqual(self.audit_events(), [])

        removed = self.run_cli(*delete, '3')
        self.assertEqual(json.loads(removed.stdout), {**identity, **counts, 'archive_files_removed': 2,
                                                      'status': 'deleted'})
        self.assertEqual(self.conversation_rows(), expected_after)
        self.assertEqual([name for name, file in files.items() if file.exists()], ['active-key'])
        events = self.audit_events()
        self.assertEqual([event[:4] for event in events],
                         [('service_conversations.delete', 'success', None, 'local-cli')])
        self.assertEqual(json.loads(events[0][4]), {**identity, **counts})

        # The same command cannot run again, and the preview shows no conversations.
        repeated = self.run_cli(*delete, '3', success=False)
        self.assertIn('expected 3 sessions, found 0', repeated.stderr)
        self.assertEqual(self.conversation_rows(), expected_after)
        self.assertEqual(json.loads(self.run_cli('service-conversations', 'show', *target).stdout)['sessions'], 0)
        self.assertEqual(len(self.audit_events()), 1)
        for process in (shown, refused, removed, repeated):
            self.assertNotIn('PRIVATE-CONVERSATION-TEXT', process.stdout + process.stderr)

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
