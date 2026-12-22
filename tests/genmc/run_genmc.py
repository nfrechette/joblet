#!/usr/bin/env python3

# Copyright Nicholas Frechette

# Runs the GenMC C++11/RC11 weak-memory model-check suite over tiny joblet trees.
#
# Modes:
#   default       Runs a local `genmc` binary on each test file under `--rc11`.
#   --docker      Runs the official `genmc/genmc` Docker image mounted at `/work`.
#   --native      Compiles and runs each test with the host C++20 compiler (smoke check).

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile


TESTS = [
	('work_mask_strand', 'test_work_mask_strand.cpp', ['-DJOBLET_GENMC_DEFER_CLEAR=0']),
	('work_mask_strand_defer', 'test_work_mask_strand.cpp', ['-DJOBLET_GENMC_DEFER_CLEAR=1']),
	('deferred_leaf_clear', 'test_deferred_leaf_clear.cpp', []),
	('free_mask_strand', 'test_free_mask_strand.cpp', []),
	('spill_counts', 'test_spill_counts.cpp', []),
	('park_event_count_acquire', 'test_park_event_count.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=0']),
	('park_event_count_relaxed', 'test_park_event_count.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=1']),
	('park_masked_event_count', 'test_park_masked_event_count.cpp', []),
	('idle_wake_acquire', 'test_idle_wake.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=0']),
	('idle_wake_relaxed', 'test_idle_wake.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=1']),
	('idle_wake_two_workers', 'test_idle_wake_two_workers.cpp', [], None),
	('idle_wake_two_workers_no_contains', 'test_idle_wake_two_workers.cpp', ['-DJOBLET_GENMC_CHECK_CONTAINS=0'], 'Assertion violation: job_taken || worker_awake'),
	('single_subtree_strand', 'test_single_subtree.cpp', ['-DJOBLET_GENMC_SINGLE_PARK=0']),
	('single_subtree_park_acquire', 'test_single_subtree.cpp', ['-DJOBLET_GENMC_SINGLE_PARK=1', '-DJOBLET_GENMC_RELAXED_WALK=0']),
	('single_subtree_park_relaxed', 'test_single_subtree.cpp', ['-DJOBLET_GENMC_SINGLE_PARK=1', '-DJOBLET_GENMC_RELAXED_WALK=1']),
	('work_mask_strand_single', 'test_work_mask_strand.cpp', ['-DJOBLET_GENMC_DEFER_CLEAR=1', '-DJOBLET_GENMC_SINGLE_SUBTREE=1']),
	('deferred_leaf_clear_single', 'test_deferred_leaf_clear.cpp', ['-DJOBLET_GENMC_SINGLE_SUBTREE=1']),
	('free_mask_strand_single', 'test_free_mask_strand.cpp', ['-DJOBLET_GENMC_SINGLE_SUBTREE=1']),
	('spill_counts_single', 'test_spill_counts.cpp', ['-DJOBLET_GENMC_SINGLE_SUBTREE=1']),
	('park_masked_event_count_single', 'test_park_masked_event_count.cpp', ['-DJOBLET_GENMC_SINGLE_SUBTREE=1']),
	('idle_wake_single', 'test_idle_wake.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=0', '-DJOBLET_GENMC_SINGLE_SUBTREE=1']),
	('work_mask_strand_domains', 'test_work_mask_strand.cpp', ['-DJOBLET_GENMC_DEFER_CLEAR=1', '-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('work_mask_strand_one_domain', 'test_work_mask_strand.cpp', ['-DJOBLET_GENMC_DEFER_CLEAR=1', '-DJOBLET_GENMC_MULTI_DOMAIN=2']),
	('deferred_leaf_clear_domains', 'test_deferred_leaf_clear.cpp', ['-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('free_mask_strand_domains', 'test_free_mask_strand.cpp', ['-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('free_mask_strand_one_domain', 'test_free_mask_strand.cpp', ['-DJOBLET_GENMC_MULTI_DOMAIN=2']),
	('spill_counts_domains', 'test_spill_counts.cpp', ['-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('park_event_count_domains', 'test_park_event_count.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=0', '-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('park_masked_event_count_domains', 'test_park_masked_event_count.cpp', ['-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('park_masked_event_count_one_domain', 'test_park_masked_event_count.cpp', ['-DJOBLET_GENMC_MULTI_DOMAIN=2']),
	('idle_wake_domains', 'test_idle_wake.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=0', '-DJOBLET_GENMC_MULTI_DOMAIN=1']),
	('idle_wake_one_domain', 'test_idle_wake.cpp', ['-DJOBLET_GENMC_RELAXED_WALK=0', '-DJOBLET_GENMC_MULTI_DOMAIN=2']),
]


def parse_args():
	default_jobs = min(4, os.cpu_count() or 1)
	parser = argparse.ArgumentParser(description='Run the joblet GenMC weak-memory model-check suite.')
	mode = parser.add_mutually_exclusive_group()
	mode.add_argument('--genmc', default='genmc', help='Path to the genmc binary (default: genmc)')
	mode.add_argument('--docker', nargs='?', const='genmc/genmc', default=None,
		help='Run GenMC inside Docker using this image (default: genmc/genmc)')
	mode.add_argument('--native', action='store_true',
		help='Compile and run each test natively with the host C++20 compiler')
	parser.add_argument('--cxx', default=os.environ.get('CXX', 'c++'),
		help='Host C++ compiler for --native mode (default: $CXX or c++)')
	parser.add_argument('--sanitizer', choices=['none', 'tsan', 'asan', 'ubsan'], default='none',
		help='Optional sanitizer for --native mode (default: none)')
	parser.add_argument('--model', default='rc11', choices=['rc11', 'imm', 'sc'],
		help='GenMC memory model flag (default: rc11)')
	parser.add_argument('--jobs', '-j', type=int, default=default_jobs,
		help='Maximum number of tests to run in parallel (default: {})'.format(default_jobs))
	parser.add_argument('--filter', default='', help='Only run tests whose names match this regex')
	parser.add_argument('--list', action='store_true', help='List available model-check tests and exit')
	return parser.parse_args()


def sanitizer_flags(sanitizer):
	if sanitizer == 'tsan':
		return ['-fsanitize=thread', '-fno-omit-frame-pointer']
	if sanitizer == 'asan':
		return ['-fsanitize=address', '-fno-omit-frame-pointer']
	if sanitizer == 'ubsan':
		return ['-fsanitize=undefined', '-fno-sanitize-recover=undefined', '-fno-omit-frame-pointer']
	return []


def unpack_entry(entry):
	if len(entry) == 4:
		return entry
	name, filename, defines = entry
	return name, filename, defines, None


def format_expected_failure_output(output, expected_error):
	lines = output.splitlines()
	for idx, line in enumerate(lines):
		if expected_error in line:
			return '\n'.join(lines[idx:])
	return output.strip()


def run_one_test(args, repo_root, entry):
	name, filename, defines, expected_error = unpack_entry(entry)
	rel_source = os.path.join('tests', 'genmc', filename)

	if args.native:
		with tempfile.TemporaryDirectory() as tmp_dir:
			exe_path = os.path.join(tmp_dir, name)
			compile_cmd = [
				args.cxx,
				'-std=c++20',
				'-O2',
				'-g',
				'-fno-exceptions',
				'-Wall',
				'-Wextra',
				'-Wshadow',
				'-Werror',
				'-pthread',
				'-Iincludes',
				'-Itests/genmc',
			] + sanitizer_flags(args.sanitizer) + defines + [rel_source, '-o', exe_path]

			proc = subprocess.run(compile_cmd, cwd=repo_root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
			output = proc.stdout
			rc = proc.returncode
			if rc == 0 and expected_error is not None:
				return name, True, 'PASS (compile-only under --native; expected GenMC failure)', ' '.join(compile_cmd), output
			if rc == 0:
				for _ in range(10):
					run_proc = subprocess.run([exe_path], cwd=repo_root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
					output += run_proc.stdout
					if run_proc.returncode != 0:
						rc = run_proc.returncode
						break
		passed = rc == 0
		return name, passed, 'PASS' if passed else 'FAIL', ' '.join(compile_cmd), output

	if args.docker is not None:
		cmd = [
			'docker', 'run', '--rm',
			'-v', '{}:/work'.format(repo_root),
			'-w', '/work',
			args.docker,
			'genmc',
			'--{}'.format(args.model),
			'--disable-estimation',
			'--disable-function-inliner',
			'--v1',
			'--',
			'-std=c++20',
			'-fno-exceptions',
			'-fno-builtin-memset',
			'-DJOBLET_GENMC=1',
			'-Iincludes',
			'-Itests/genmc',
		] + defines + [rel_source]
	else:
		cmd = [
			args.genmc,
			'--{}'.format(args.model),
			'--disable-estimation',
			'--disable-function-inliner',
			'--v1',
			'--',
			'-std=c++20',
			'-fno-exceptions',
			'-fno-builtin-memset',
			'-DJOBLET_GENMC=1',
			'-Iincludes',
			'-Itests/genmc',
		] + defines + [rel_source]

	proc = subprocess.run(cmd, cwd=repo_root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
	if expected_error is not None:
		passed = proc.returncode == 42 and expected_error in proc.stdout
		status = 'PASS (expected failure)' if passed else 'FAIL (expected: {})'.format(expected_error)
		output = format_expected_failure_output(proc.stdout, expected_error) if passed else proc.stdout
		return name, passed, status, ' '.join(cmd), output

	passed = proc.returncode == 0
	return name, passed, 'PASS' if passed else 'FAIL', ' '.join(cmd), proc.stdout


def main():
	args = parse_args()

	selected = TESTS
	if args.filter:
		pattern = re.compile(args.filter)
		selected = [entry for entry in TESTS if pattern.search(entry[0])]
		if not selected:
			print('No GenMC test matched --filter {}'.format(args.filter), file=sys.stderr)
			return 1

	if args.list:
		for entry in selected:
			name, filename, defines, expected_error = unpack_entry(entry)
			extra = (' ' + ' '.join(defines)) if defines else ''
			suffix = ' [expected failure]' if expected_error is not None else ''
			print('{}: {}{}{}'.format(name, filename, extra, suffix))
		return 0

	script_dir = os.path.dirname(os.path.abspath(__file__))
	repo_root = os.path.dirname(os.path.dirname(script_dir))

	max_workers = max(1, min(args.jobs, len(selected)))
	failed = []

	with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
		futures = [pool.submit(run_one_test, args, repo_root, entry) for entry in selected]
		for future in concurrent.futures.as_completed(futures):
			name, passed, status, cmd_str, output = future.result()
			print('=== [{}] {} ==='.format(name, status), flush=True)
			print('+ {}'.format(cmd_str), flush=True)
			if output.strip():
				print(output.strip(), flush=True)
			if not passed:
				failed.append(name)

	passed = len(selected) - len(failed)
	print('{} of {} GenMC tests passed'.format(passed, len(selected)), flush=True)
	if failed:
		print('Failed: {}'.format(', '.join(sorted(failed))), file=sys.stderr)
		return 1

	return 0


if __name__ == '__main__':
	sys.exit(main())
