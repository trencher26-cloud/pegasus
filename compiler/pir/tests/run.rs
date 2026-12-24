//! The execution corpus (tests/run): each file is a one-file package whose
//! `main` must return the value in its `//@ result:` header (as rendered by
//! `interp::show`) or trap with a message containing its `//@ trap:` text.
//! Lines `//@ output: TEXT` after it give what the program prints, line by line.
//! Every accept case of the semantic corpus must also lower to verifier-clean
//! PIR and run without trapping.

use pegasus_pir::interp::{show, Interp, Limits};
use pegasus_sema::source::FsLoader;
use std::path::{Path, PathBuf};

fn root() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests")
}

/// Ok(rendered result) or Err(trap message); panics on compile errors.
fn run(dir: &Path, file: &str) -> Result<String, String> {
    let (r, _, _) = run_traced(dir, file);
    r
}

/// Also returns the interpreter's drop trace and what the program printed.
fn run_traced(dir: &Path, file: &str) -> (Result<String, String>, Vec<String>, String) {
    let loader = FsLoader {
        root: dir.to_path_buf(),
    };
    let f2 = file.to_string();
    let (a, r) = pegasus_sema::check_package_with(&loader, file, move |s| {
        let c = pegasus_pir::compile(s).expect("package has errors");
        assert!(
            c.verify_errors.is_empty(),
            "{f2}: PIR verification failed: {:#?}",
            c.verify_errors
        );
        assert!(c.errors.is_empty(), "{f2}: lowering errors: {:?}", c.errors);
        let main = c.main.expect("no main");
        let mut out = Vec::new();
        let mut it = Interp::with_output(&c.module, Limits::default(), Box::new(&mut out));
        let r = match it.call(main, vec![]) {
            Ok(v) => Ok(show(&c.module, &c.module.funcs[main as usize].ret, &v)),
            Err(t) => Err(t.message),
        };
        let drops = std::mem::take(&mut it.drops);
        drop(it);
        (r, drops, String::from_utf8(out).expect("output is UTF-8"))
    });
    assert!(!a.has_errors(), "{file}: {}", a.render().join("\n"));
    r
}

#[test]
fn execution_corpus() {
    let dir = root().join("run");
    let n = check_dir(&dir);
    assert!(n >= 14);
}

/// tests/native: the native backend's corpus (tools/native_diff.py compares
/// native executables with the interpreter; this checks the interpreter
/// against each file's header).
#[test]
fn native_corpus_headers() {
    let n = check_dir(&root().join("native"));
    assert!(n >= 9);
}

fn check_dir(dir: &Path) -> usize {
    let dir = dir.to_path_buf();
    let mut files: Vec<_> = std::fs::read_dir(&dir)
        .unwrap()
        .map(|e| e.unwrap().path())
        .filter(|p| p.extension().is_some_and(|e| e == "peg"))
        .collect();
    files.sort();
    let mut failures = Vec::new();
    for f in &files {
        let name = f.file_name().unwrap().to_str().unwrap();
        let src = std::fs::read_to_string(f).unwrap();
        let header = src.lines().next().unwrap_or("");
        let (got, drops, out) = run_traced(&dir, name);
        let want: Vec<&str> = src
            .lines()
            .filter_map(|l| l.strip_prefix("//@ output:"))
            .map(|l| l.strip_prefix(' ').unwrap_or(l))
            .collect();
        if out.split_terminator('\n').collect::<Vec<_>>() != want {
            failures.push(format!("{name}: printed {out:?}, expected {want:?}"));
        }
        if let Some(want) = src
            .lines()
            .nth(1)
            .and_then(|l| l.strip_prefix("//@ drops: "))
        {
            let want: Vec<&str> = want.split(", ").collect();
            if drops != want {
                failures.push(format!("{name}: drops {drops:?}, expected {want:?}"));
            }
        }
        let ok = if let Some(want) = header.strip_prefix("//@ result: ") {
            got.as_deref() == Ok(want.trim())
        } else if let Some(want) = header.strip_prefix("//@ trap: ") {
            matches!(&got, Err(m) if m.contains(want.trim()))
        } else {
            false
        };
        if !ok {
            failures.push(format!("{name}: header `{header}`, got {got:?}"));
        }
    }
    assert!(failures.is_empty(), "{}", failures.join("\n"));
    files.len()
}

#[test]
fn semantic_accept_corpus_runs() {
    let dir = root().join("sema/accept");
    for e in std::fs::read_dir(&dir).unwrap() {
        let p = e.unwrap().path();
        let name = p.file_name().unwrap().to_str().unwrap().to_string();
        if let Err(t) = run(&dir, &name) {
            panic!("{name}: trapped: {t}");
        }
    }
}

/// Reading an element loads the element, not the array around it: whole-array
/// loads made such programs hundreds of times slower and took LLVM minutes to
/// compile (CHANGELOG-PIR0.6e). `for` over an array copies it once.
#[test]
fn element_reads_do_not_load_the_array() {
    let dir = std::env::temp_dir().join(format!("pegasus-reads-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(
        dir.join("reads.peg"),
        "struct S {\n    rows: [[i32; 64]; 64]\n}\n\
         fn read(s: S, xs: [i32; 64], i: usize, j: usize) -> i32 = s.rows[i][j - 1] + xs[i]\n\
         fn main() -> i32 {\n    var m = [[1; 64]; 64]\n    var i: usize = 0\n    var t = 0\n    \
         while i < 64 {\n        t += m[i][i]\n        i += 1\n    }\n    \
         for x in m[3] {\n        t += x\n    }\n    t + read(S { rows: m }, m[0], 1, 2)\n}\n",
    )
    .unwrap();
    let loader = FsLoader { root: dir.clone() };
    let (a, text) = pegasus_sema::check_package_with(&loader, "reads.peg", |s| {
        pegasus_pir::compile(s).unwrap().module.to_string()
    });
    assert!(!a.has_errors(), "{}", a.render().join("\n"));
    let _ = std::fs::remove_dir_all(&dir);
    // `index %v[%i]` picks an element out of a loaded array.
    assert!(!text.contains("= index %"), "{text}");
}

/// A constant is evaluated at every use, so its initializer must not print,
/// however far away the `print` is; one that only computes is fine.
#[test]
fn constants_do_not_print() {
    let dir = std::env::temp_dir().join(format!("pegasus-consts-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let errors = |body: &str, konst: &str| {
        let src = format!(
            "use std.io\nfn loud() -> i32 {{\n    {body}\n    3\n}}\nfn quiet() -> i32 = 4\n\
             const N: i32 = {konst}\nfn main() -> i32 = N + loud()\n"
        );
        std::fs::write(dir.join("c.peg"), src).unwrap();
        let loader = FsLoader { root: dir.clone() };
        let (a, codes) = pegasus_sema::check_package_with(&loader, "c.peg", |s| {
            let c = pegasus_pir::compile(s).expect("package has errors");
            c.errors.iter().map(|e| e.code).collect::<Vec<_>>()
        });
        assert!(!a.has_errors(), "{}", a.render().join("\n"));
        codes
    };
    assert_eq!(errors("io.print(1)", "loud()"), ["L004"]);
    assert_eq!(errors("io.print(1)", "quiet() + loud()"), ["L004"]);
    let by_value = "let f: fn(i32) -> () = io.print\n    f(1)";
    assert_eq!(errors(by_value, "loud()"), ["L004"]);
    let closure = "let f = (n: i32) => io.print(n)\n    f(1)";
    assert_eq!(errors(closure, "loud()"), ["L004"]);
    assert!(errors("io.print(1)", "quiet()").is_empty());
    let _ = std::fs::remove_dir_all(&dir);
}
