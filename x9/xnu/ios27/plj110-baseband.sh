# Sourced by build.sh. The PLJ110 workspace may be on a shared output volume:
# never compile QcomBaseband from the checkout that happens to own that volume.
plj110_bb_identity() {
    local LC_ALL=C f
    (
        cd "$1" || exit 1
        for f in *.h *.cpp; do
            [[ -f "$f" && ! -L "$f" ]] || exit 1
            shasum -a 256 -- "$f" || exit 1
        done
    ) | shasum -a 256 | cut -d ' ' -f 1
}

plj110_bb_stage() {
    local source="$1" target="$2" expected="$3" staged
    local dest="$target/baseband/qcom/baseband"
    git -C "$target/work" apply --whitespace=nowarn "$profile/0061-plj110-local-baseband.patch"
    mkdir -p "$dest" "$target/kernel"
    cp "$source"/*.{h,cpp} "$dest/"
    staged=$(plj110_bb_identity "$dest")
    [[ "$staged" == "$expected" ]] || {
        echo "QcomBaseband sources changed during PLJ110 preparation" >&2; return 1;
    }
    # The bridge refers back to kernel/src/bsd/dev in the same overlaid tree.
    ln -s ../work "$target/kernel/src"
}
