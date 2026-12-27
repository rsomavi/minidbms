#!/usr/bin/env python3
"""
Test runner for all SQL engine tests.
Executes all test files and displays a summary.
"""

import subprocess
import sys
import os


def run_test_file(test_file):
    """Run a single test file and return the result."""
    print(f"\n{'=' * 60}")
    print(f"Running: {test_file}")
    print('=' * 60)
    
    result = subprocess.run(
        [sys.executable, test_file],
        capture_output=True,
        text=True
    )
    
    # Print the output
    print(result.stdout)
    if result.stderr:
        print("STDERR:", result.stderr)

    combined_output = f"{result.stdout}\n{result.stderr}" if result.stderr else result.stdout
    reported_failure = "FAIL" in combined_output
    success = (result.returncode == 0) and not reported_failure

    return success, reported_failure, result.returncode


def main():
    """Run all test files and display summary."""
    print("=" * 60)
    print("SQL ENGINE TEST SUITE")
    print("=" * 60)
    
    # Get the tests directory
    tests_dir = os.path.dirname(os.path.abspath(__file__))
    
    # Test files to run
    test_files = [
        "test_group_by.py",
        "test_queries.py",
        "test_sql_engine.py"
    ]
    
    results = {}
    
    for test_file in test_files:
        test_path = os.path.join(tests_dir, test_file)
        
        if not os.path.exists(test_path):
            print(f"\n⚠️  SKIP: {test_file} not found")
            results[test_file] = False
            continue
        
        success, reported_failure, returncode = run_test_file(test_path)
        results[test_file] = {
            "passed": success,
            "reported_failure": reported_failure,
            "returncode": returncode,
        }
    
    # Print summary
    print("\n" + "=" * 60)
    print("SUMMARY")
    print("=" * 60)
    
    all_passed = True
    passed_files = 0
    failed_files = []

    for test_file, result in results.items():
        passed = result["passed"]
        status = "PASS" if passed else "FAIL"
        print(f"{status}: {test_file}")
        if not passed:
            all_passed = False
            failed_files.append(test_file)
        else:
            passed_files += 1

    print()
    print("=" * 60)
    if all_passed:
        print("ALL TESTS PASSED")
    else:
        print("SOME TESTS FAILED")
    print(f"{passed_files} test files passed, {len(failed_files)} test files failed")
    if failed_files:
        print("Failed files:")
        for test_file in failed_files:
            print(f"- {test_file}")
    print("=" * 60)
    
    return 0 if all_passed else 1


if __name__ == "__main__":
    sys.exit(main())
