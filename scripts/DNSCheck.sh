#!/usr/bin/env bash

domain="duckduckgo.com"
external_resolver="1.1.1.1"

check_dns() {
    local answer
    local dig_status
    answer=$(dig "$@" "$domain" A +time=2 +tries=1 +short 2>/dev/null)
    dig_status=$?
    [[ $dig_status -eq 0 && -n "$answer" ]]
}

check_dns > /dev/null &
local_pid=$!

check_dns "@$external_resolver" > /dev/null &
external_pid=$!

if wait "$local_pid"; then
    local_ok=true
else
    local_ok=false
fi

if wait "$external_pid"; then
    external_ok=true
else
    external_ok=false
fi

if [[ "$external_ok" == true ]]; then
    if [[ "$local_ok" == true ]]; then
        $(eww update DNSCheck=1)
        echo 1
    else
        $(eww update DNSCheck=-2)
        echo -2
    fi
else
    if [[ "$local_ok" == true ]]; then
        $(eww update DNSCheck=-1)
        echo -1
    else
        $(eww update DNSCheck=0)
        echo 0
    fi
fi
