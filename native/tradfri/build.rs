fn main() {
    println!("cargo:rerun-if-changed=src/coap.c");
    println!("cargo:rerun-if-env-changed=LIBCOAP_DIR");
    println!("cargo:rerun-if-env-changed=LIGHTHOME_LIBCOAP_BACKEND");
    let mut build = cc::Build::new();
    build.file("src/coap.c").flag_if_supported("-std=c11");

    if let Some(prefix) = std::env::var_os("LIBCOAP_DIR") {
        let prefix = std::path::PathBuf::from(prefix);
        build
            .include(prefix.join("include"))
            .compile("tradfri_coap");
        println!(
            "cargo:rustc-link-search=native={}",
            prefix.join("lib").display()
        );
        println!("cargo:rustc-link-lib=dylib=coap-3");
    } else {
        let package = match std::env::var("LIGHTHOME_LIBCOAP_BACKEND").as_deref() {
            Ok("gnutls") => "libcoap-3-gnutls",
            Ok("openssl") | Err(std::env::VarError::NotPresent) => "libcoap-3-openssl",
            _ => panic!("LIGHTHOME_LIBCOAP_BACKEND must be openssl or gnutls"),
        };
        let library = pkg_config::Config::new()
            .atleast_version("4.3.1")
            .cargo_metadata(false)
            .probe(package)
            .unwrap_or_else(|error| panic!("install the {package} development package: {error}"));
        build
            .includes(library.include_paths)
            .compile("tradfri_coap");
        pkg_config::Config::new().probe(package).unwrap();
    }
}
