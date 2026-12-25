#!/usr/bin/env bash
# fetch_traces.sh: downloads the start of six production traces. About 250 MB, into
# third_party/traces/ (not committed).
#
# Source: the public collection of the libCacheSim authors, https://github.com/cacheMon/cache_dataset,
# in its "oracleGeneral" format. The full files have up to 23 GB. They are compressed as one stream,
# so the first bytes of a file are the first requests of the trace, and that is all we fetch.
#
# Who published the traces first:
#   twitter     Yang et al., "A large scale analysis of hundreds of in-memory cache clusters at
#               Twitter", OSDI 2020. https://github.com/twitter/cache-trace (CC-BY 4.0).
#               The collection keeps a random 10% of the objects of each cluster ("sample10").
#   meta        https://cachelib.org/docs/Cache_Library_User_Guides/Cachebench_FB_HW_eval
#   wikipedia   https://wikitech.wikimedia.org/wiki/Analytics/Data_Lake/Traffic/Caching
set -euo pipefail
cd "$(dirname "$0")/.."
target=third_party/traces
bucket=https://cache-datasets.s3.amazonaws.com/cache_dataset_oracleGeneral
bytes=$((40 * 1024 * 1024))
mkdir -p $target
fetch() {
    [ -f "$target/$1.zst" ] && return
    curl --fail --silent --show-error --range 0-$((bytes - 1)) \
         --output "$target/$1.part" "$bucket/$2"
    mv "$target/$1.part" "$target/$1.zst"
    echo "$1: $(stat -c %s "$target/$1.zst") bytes"
}
export -f fetch
export target bucket bytes
xargs -P 6 -L 1 bash -c 'set -e; fetch "$0" "$1"' <<'LIST'
twitter_52 2020_twitter/cluster52.oracleGeneral.sample10.zst
twitter_45 2020_twitter/cluster45.oracleGeneral.sample10.zst
meta_kv 2022_metaKV/meta_kvcache_traces_1.oracleGeneral.bin.zst
meta_cdn 2022_metaCDN/meta_rprn.oracleGeneral.zst
meta_storage 2022_metaStorage/block_traces_1.oracleGeneral.bin.zst
wikipedia 2019_wiki/wiki_2019t.oracleGeneral.zst
LIST
