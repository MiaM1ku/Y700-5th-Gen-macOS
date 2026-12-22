// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MetalCacheDir.h"

#include <assert.h>
#include <dirent.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

static int removeEntry(const char *path, const struct stat *, int, struct FTW *)
{
    return remove(path);
}

static void removeTree(const char *path)
{
    nftw(path, removeEntry, 32, FTW_DEPTH | FTW_PHYS);
}

static bool hasResidualFiles(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return false;
    bool found = false;
    while (struct dirent *ent = readdir(d)) {
        if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static void testWritableFirstCandidate(const char *root)
{
    char cache[256], temp[256];
    snprintf(cache, sizeof(cache), "%s/t1/C/", root);
    snprintf(temp, sizeof(temp), "%s/t1/T/", root);
    mkdir((std::string(root) + "/t1").c_str(), 0700);
    mkdir(cache, 0700);
    mkdir(temp, 0700);

    char candidates[5][512] = {};
    buildMetalCacheCandidates(cache, temp, "com.example.App", "App", candidates);
    char expected[512];
    snprintf(expected, sizeof(expected), "%scom.apple.metal/com.example.App/", cache);
    assert(strcmp(candidates[0], expected) == 0);
    assert(strcmp(candidates[1], cache) == 0);
    snprintf(expected, sizeof(expected), "%scom.example.App/", cache);
    assert(strcmp(candidates[2], expected) == 0);
    assert(strcmp(candidates[3], temp) == 0);
    assert(strcmp(candidates[4], "/private/var/tmp/") == 0);

    char m2v[544] = {};
    assert(probeMetalCacheDir(candidates[0], m2v, sizeof(m2v)));
    snprintf(expected, sizeof(expected), "%scom.apple.metal/com.example.App/m2v", cache);
    assert(strcmp(m2v, expected) == 0);
    assert(!hasResidualFiles((std::string(m2v) + "/v1").c_str()));
}

static void testHalfmodesRejectsShallowAndFallsThrough(const char *root)
{
    char cache[256], temp[256];
    snprintf(cache, sizeof(cache), "%s/t2/C/", root);
    snprintf(temp, sizeof(temp), "%s/t2/T/", root);
    mkdir((std::string(root) + "/t2").c_str(), 0700);
    mkdir(cache, 0700);
    mkdir(temp, 0700);

    char candidates[5][512] = {};
    buildMetalCacheCandidates(cache, temp, nullptr, "iconservicesagent", candidates);

    char firstM2v[544], firstV1[576];
    snprintf(firstM2v, sizeof(firstM2v), "%sm2v", candidates[0]);
    snprintf(firstV1, sizeof(firstV1), "%s/v1", firstM2v);
    assert(mkdir(firstM2v, 0755) == 0);
    assert(mkdir(firstV1, 0555) == 0);

    // Shallow access(m2v, W_OK) would succeed here, but probing m2v/v1 must reject it.
    assert(access(firstM2v, W_OK) == 0);
    char picked[544] = {};
    assert(!probeMetalCacheDir(candidates[0], picked, sizeof(picked)));
    assert(!hasResidualFiles(firstV1));

    // Candidate 1 (<cache>/m2v) succeeds.
    assert(probeMetalCacheDir(candidates[1], picked, sizeof(picked)));
    char expected[544];
    snprintf(expected, sizeof(expected), "%sm2v", cache);
    assert(strcmp(picked, expected) == 0);

    chmod(firstV1, 0755);
}

static void testCleanupWhenV1CreationDenied(const char *root)
{
    char base[256];
    snprintf(base, sizeof(base), "%s/t3/", root);
    mkdir(base, 0700);

    char m2v[544], v1[576];
    snprintf(m2v, sizeof(m2v), "%sm2v", base);
    snprintf(v1, sizeof(v1), "%s/v1", m2v);

    // Pre-create m2v read-only? Wait: if m2v is newly created, v1 succeeds; test read-only pre-existing m2v.
    assert(mkdir(m2v, 0555) == 0);
    char picked[544] = {};
    assert(!probeMetalCacheDir(base, picked, sizeof(picked)));
    struct stat st = {};
    assert(stat(v1, &st) != 0);
    chmod(m2v, 0755);
}

static void testReadOnlyAllCandidatesReturnsZeroWritable(const char *root)
{
    char ro[256];
    snprintf(ro, sizeof(ro), "%s/t4/", root);
    mkdir(ro, 0555);
    char picked[544] = {};
    assert(!probeMetalCacheDir(ro, picked, sizeof(picked)));
    char m2v[544];
    snprintf(m2v, sizeof(m2v), "%sm2v", ro);
    struct stat st = {};
    assert(stat(m2v, &st) != 0);
    chmod(ro, 0755);
}

int main(void)
{
    assert(geteuid() != 0);
    char tmpl[] = "/tmp/metal-cache-dir-XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != nullptr);

    testWritableFirstCandidate(root);
    testHalfmodesRejectsShallowAndFallsThrough(root);
    testCleanupWhenV1CreationDenied(root);
    testReadOnlyAllCandidatesReturnsZeroWritable(root);

    removeTree(root);
    return 0;
}
