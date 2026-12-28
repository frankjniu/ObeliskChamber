// Set by make-release-linux.sh --native together with Cargo's native-linux feature.
export const nativeLinux = import.meta.env?.VITE_NATIVE_LINUX === '1';
