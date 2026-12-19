"""Check that the required tests actually ran in the CTest JUnit report."""
import argparse
import xml.etree.ElementTree as ET


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report")
    parser.add_argument("tests", nargs="+")
    args = parser.parse_args()
    cases = ET.parse(args.report).findall(".//testcase")
    for name in args.tests:
        matches = [case for case in cases if case.get("name") == name]
        if len(matches) != 1 or matches[0].get("status") != "run" or any(
                matches[0].find(kind) is not None for kind in ("skipped", "failure", "error")):
            raise SystemExit(f"Expected one completed, passing CTest case for {name}")


if __name__ == "__main__":
    main()
