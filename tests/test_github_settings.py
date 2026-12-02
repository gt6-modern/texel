"""Validate the recorded API snapshot; these tests do not query live GitHub."""
import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class GitHubSettingsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = json.loads((ROOT / 'docs/github-settings.json').read_text(encoding='utf-8'))

    def ruleset(self, name):
        matches = [r for r in self.data['rulesets'] if r['name'] == name]
        self.assertEqual(1, len(matches), name)
        return matches[0]

    def test_repository_and_security_settings(self):
        repo = self.data['repository']
        self.assertEqual('public', repo['visibility'])
        self.assertEqual('master', repo['default_branch'])
        self.assertFalse(repo['allow_merge_commit'])
        for key in ['allow_squash_merge', 'allow_rebase_merge', 'allow_auto_merge',
                    'allow_update_branch', 'delete_branch_on_merge']:
            self.assertTrue(repo[key], key)
        for key in ['secret_scanning', 'secret_scanning_push_protection', 'dependabot_security_updates']:
            self.assertEqual('enabled', repo['security_and_analysis'][key]['status'])
        self.assertTrue(self.data['private_vulnerability_reporting']['enabled'])
        self.assertTrue(self.data['immutable_releases']['enabled'])

    def test_actions_and_codeql(self):
        self.assertTrue(self.data['actions']['permissions']['sha_pinning_required'])
        self.assertEqual({'default_workflow_permissions': 'read', 'can_approve_pull_request_reviews': False},
                         self.data['actions']['workflow_permissions'])
        self.assertEqual('configured', self.data['codeql']['state'])
        self.assertEqual(['actions', 'python'], self.data['codeql']['languages'])

    def test_approvals_are_bypassable_only_for_org_admins(self):
        """审批与状态检查必须分属两个规则集。

        GitHub 不允许任何人批准自己的 PR(`422 Can not approve your own pull
        request`),所以"作者一个人也能合"只能靠 bypass;而 bypass 会绕过**所在规则集的
        全部规则**——把审批和要求检查放在同一个规则集里,admin 就能连红 CI 一起合过去。
        """
        approvals = self.ruleset("Default branch approvals")
        self.assertEqual("branch", approvals["target"])
        self.assertEqual("active", approvals["enforcement"])
        self.assertEqual({"ref_name": {"include": ["~DEFAULT_BRANCH"], "exclude": []}},
                         approvals["conditions"])
        self.assertEqual([{"actor_id": None, "actor_type": "OrganizationAdmin",
                           "bypass_mode": "always"}], approvals["bypass_actors"])
        rules = {r["type"]: r.get("parameters", {}) for r in approvals["rules"]}
        self.assertEqual({"pull_request", "copilot_code_review"}, set(rules))
        review = rules["pull_request"]
        self.assertEqual(1, review["required_approving_review_count"])
        for key in ["require_code_owner_review", "dismiss_stale_reviews_on_push",
                    "required_review_thread_resolution"]:
            self.assertTrue(review[key], key)
        self.assertFalse(review["require_last_push_approval"])
        self.assertTrue(rules["copilot_code_review"]["review_on_push"])
        # 状态检查不在这一个规则集里:否则被 bypass 一起带走。
        self.assertNotIn("required_status_checks", rules)

    def test_checks_ruleset_has_no_bypass(self):
        governance = self.ruleset("Default branch governance")
        self.assertEqual("branch", governance["target"])
        self.assertEqual("active", governance["enforcement"])
        self.assertEqual({"ref_name": {"include": ["~DEFAULT_BRANCH"], "exclude": []}},
                         governance["conditions"])
        self.assertEqual([], governance["bypass_actors"])
        rules = {r["type"]: r.get("parameters", {}) for r in governance["rules"]}
        self.assertEqual({"deletion", "non_fast_forward", "required_status_checks"}, set(rules))
        checks = rules["required_status_checks"]
        self.assertTrue(checks["strict_required_status_checks_policy"])
        self.assertEqual([{"context": "CI required", "integration_id": 15368}],
                         checks["required_status_checks"])
        # External-fork analysis is a prerequisite; advisory mode must not silently become required.
        self.assertNotIn("code_scanning", rules)

    def test_no_bypass_may_cover_a_required_check(self):
        """这条是"拆两个规则集"的理由本身:凡是带 required_status_checks 的规则集,
        都不许有 bypass —— 否则 admin 能绕过红 CI。"""
        for ruleset in self.data["rulesets"]:
            types = {r["type"] for r in ruleset["rules"]}
            if "required_status_checks" in types:
                self.assertEqual([], ruleset["bypass_actors"], ruleset["name"])

    def test_version_tags_cannot_move_or_be_deleted(self):
        tags = next(r for r in self.data['rulesets'] if r['target'] == 'tag')
        self.assertEqual('active', tags['enforcement'])
        self.assertEqual([], tags['bypass_actors'])
        self.assertEqual({'ref_name': {'include': ['refs/tags/v*'], 'exclude': []}}, tags['conditions'])
        self.assertEqual({'deletion', 'non_fast_forward'}, {r['type'] for r in tags['rules']})

    def test_environment_approval_and_ref_policies(self):
        envs = {e['name']: e for e in self.data['environments']}
        self.assertEqual({'release', 'pypi-importer', 'pypi-compiler', 'maven-central'}, set(envs))
        for name, env in envs.items():
            self.assertEqual({'protected_branches': False, 'custom_branch_policies': True},
                             env['deployment_branch_policy'])
            self.assertEqual(0, env['wait_timer'])
            expected = [{'name': 'v*', 'type': 'tag'}]
            if name == 'release':
                expected.insert(0, {'name': 'master', 'type': 'branch'})
                self.assertFalse(env['can_admins_bypass'])
                self.assertFalse(env['prevent_self_review'])
                self.assertEqual([{'type': 'User', 'id': 31504595}, {'type': 'User', 'id': 308664957}],
                                 env['reviewers'])
            else:
                self.assertEqual([], env['reviewers'])
            self.assertEqual(expected, env['deployment_policies'])

    def test_no_volatile_resource_metadata(self):
        def visit(value, path=()):
            if isinstance(value, dict):
                for key, item in value.items():
                    self.assertNotIn(key, {'node_id', 'created_at', 'updated_at', 'html_url'})
                    self.assertFalse(key.endswith('_url'), key)
                    if key == 'id':
                        self.assertIn('reviewers', path)
                    visit(item, path + (key,))
            elif isinstance(value, list):
                for item in value:
                    visit(item, path)
        visit(self.data)


if __name__ == '__main__':
    unittest.main()
