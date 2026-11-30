fn main() {
    println!("cargo:rerun-if-changed=Cargo.lock");
    println!("cargo:rerun-if-env-changed=XSPEAK_BUILD_ID");
    let build_id = std::env::var("XSPEAK_BUILD_ID").unwrap_or_default();
    println!("cargo:rustc-env=XSPEAK_BUILD_ID={build_id}");
    let phonon_version = include_str!("Cargo.lock")
        .split("[[package]]")
        .find(|package| package.lines().any(|line| line == "name = \"ptts\""))
        .and_then(|package| {
            package
                .lines()
                .find_map(|line| line.strip_prefix("version = \"")?.strip_suffix('"'))
        })
        .expect("missing Phonon package version in Cargo.lock");
    println!("cargo:rustc-env=XSPEAK_PHONON_VERSION={phonon_version}");
}
