/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0 (the "License").  See the NOTICE file
 * distributed with this work for additional information regarding copyright
 * ownership.  You may not use this file except in compliance with the License.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */
/*
 * Copyright (C) 2014-2015 Cloudius Systems, Ltd.
 */

#include <filesystem>

#include <seastar/testing/random.hh>
#include <seastar/testing/test_case.hh>
#include <seastar/testing/thread_test_case.hh>
#include <seastar/testing/test_runner.hh>

#include <seastar/core/reactor.hh>
#include <seastar/core/smp.hh>
#include <seastar/core/coroutine.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/condition-variable.hh>
#include <seastar/core/file.hh>
#include <seastar/core/layered_file.hh>
#include <seastar/core/thread.hh>
#include <seastar/core/stall_sampler.hh>
#include <seastar/core/aligned_buffer.hh>
#include <seastar/core/align.hh>
#include <seastar/core/io_intent.hh>
#include <seastar/core/sleep.hh>
#include <seastar/util/assert.hh>
#include <seastar/util/tmp_file.hh>
#include <seastar/util/alloc_failure_injector.hh>
#include <seastar/util/closeable.hh>
#include <seastar/util/defer.hh>
#include <seastar/util/internal/magic.hh>
#include <seastar/util/internal/iovec_utils.hh>
#include <seastar/util/later.hh>
#include <seastar/core/internal/uname.hh>

#include <iostream>
#include <sys/statfs.h>
#include <fcntl.h>

#include "core/file-impl.hh"

using namespace seastar;
namespace fs = std::filesystem;

constexpr open_flags default_create_open_flags = open_flags::rw | open_flags::create;

SEASTAR_TEST_CASE(open_flags_test) {
    open_flags flags = default_create_open_flags | open_flags::exclusive;
    BOOST_REQUIRE(std::underlying_type_t<open_flags>(flags) ==
                  (std::underlying_type_t<open_flags>(open_flags::rw) |
                   std::underlying_type_t<open_flags>(open_flags::create) |
                   std::underlying_type_t<open_flags>(open_flags::exclusive)));

    open_flags mask = open_flags::create  | open_flags::exclusive;
    BOOST_REQUIRE((flags & mask) == mask);
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(access_flags_test) {
    access_flags flags = access_flags::read | access_flags::write  | access_flags::execute;
    BOOST_REQUIRE(std::underlying_type_t<open_flags>(flags) ==
                  (std::underlying_type_t<open_flags>(access_flags::read) |
                   std::underlying_type_t<open_flags>(access_flags::write) |
                   std::underlying_type_t<open_flags>(access_flags::execute)));
    return make_ready_future<>();
}

SEASTAR_TEST_CASE(file_exists_test) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, default_create_open_flags).get();
        f.close().get();
        auto exists = file_exists(filename).get();
        BOOST_REQUIRE(exists);
        remove_file(filename).get();
        exists = file_exists(filename).get();
        BOOST_REQUIRE(!exists);
    });
}

SEASTAR_TEST_CASE(handle_bad_alloc_test) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, default_create_open_flags).get();
        f.close().get();
        bool exists = false;
        memory::with_allocation_failures([&] {
            exists = file_exists(filename).get();
        });
        BOOST_REQUIRE(exists);
    });
}

SEASTAR_TEST_CASE(file_access_test) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, default_create_open_flags).get();
        f.close().get();
        auto is_accessible = file_accessible(filename, access_flags::read | access_flags::write).get();
        BOOST_REQUIRE(is_accessible);
    });
}

// Test that a file handle can be transferred to another shard, and
// that a file obtained from the handle is the same one, as it was
// when the file was opened.
SEASTAR_TEST_CASE(file_ro_dup_test) {
    if (seastar::this_smp_shard_count() < 2) {
        fmt::print("This test needs at least 2 shards to run\n");
        return make_ready_future<>();
    }
    return tmp_dir::do_with([] (tmp_dir& t) -> future<> {
        struct file_open_info {
            seastar::file_handle handle;
            struct stat st;
        };
        auto fi = co_await smp::submit_to(0, [&t] () -> future<file_open_info> {
            sstring filename = (t.get_path() / "testfile.tmp").native();
            auto f = co_await open_file_dma(filename, open_flags::ro | open_flags::create);
            auto st = co_await f.stat();
            auto fh = f.dup();
            co_await f.close();
            co_return file_open_info{ std::move(fh), st };
        });
        co_await smp::submit_to(1, [fi = std::move(fi)] () mutable -> future<> {
            auto f = std::move(fi.handle).to_file();
            auto st = co_await f.stat();
            BOOST_REQUIRE_EQUAL(st.st_dev, fi.st.st_dev);
            BOOST_REQUIRE_EQUAL(st.st_ino, fi.st.st_ino);
        });
    });
}

// Test that non-read-only files do not generate file-handle, but throw
SEASTAR_TEST_CASE(file_rw_dup_test) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();
        BOOST_REQUIRE_THROW(f.dup(), std::runtime_error);
    });
}

SEASTAR_TEST_CASE(file_mmap_test) {
    return tmp_dir::do_with([] (tmp_dir& t) -> future<> {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = co_await open_file_dma(filename, open_flags::rw | open_flags::create);
        co_await f.truncate(4096);
        auto map = co_await f.mmap(4096, mmap_prot::read | mmap_prot::write, mmap_private::no, 0);
        BOOST_CHECK_EQUAL(map.size(), 4096);
        // Write null-terminated string to the map.
        std::string_view str = "Hello, mmap!";
        std::memcpy(map.get(), str.data(), str.size() + 1);
        std::string_view map_str{reinterpret_cast<const char*>(map.get()), str.size()};
        BOOST_CHECK_EQUAL(map_str, str);
        co_await map.flush();
        co_await map.unmap();
        // Read the string back through the file, using dma_read.
        auto buf = allocate_aligned_buffer<char>(4096, 4096);
        co_await f.dma_read(0, buf.get(), 4096);
        std::string_view buf_str{buf.get(), str.size()};
        BOOST_CHECK_EQUAL(buf_str, str);
        co_await f.close();
    });
}

struct file_test {
    file_test(file&& f) : f(std::move(f)) {}
    file f;
    semaphore sem = { 0 };
    semaphore par = { 1000 };
};

SEASTAR_TEST_CASE(test1) {
    // Note: this tests generates a file "testfile.tmp" with size 4096 * max (= 40 MB).
  return tmp_dir::do_with([] (tmp_dir& t) {
    static constexpr auto max = 10000;
    sstring filename = (t.get_path() / "testfile.tmp").native();
    return open_file_dma(filename, default_create_open_flags).then([filename] (file f) {
        auto ft = new file_test{std::move(f)};
        for (size_t i = 0; i < max; ++i) {
            // Don't wait for future, use semaphore to signal when done instead.
            (void)ft->par.wait().then([ft, i] {
                auto wbuf = allocate_aligned_buffer<unsigned char>(4096, 4096);
                std::fill(wbuf.get(), wbuf.get() + 4096, i);
                auto wb = wbuf.get();
                (void)ft->f.dma_write(i * 4096, wb, 4096).then(
                        [ft, i, wbuf = std::move(wbuf)] (size_t ret) mutable {
                    BOOST_REQUIRE(ret == 4096);
                    auto rbuf = allocate_aligned_buffer<unsigned char>(4096, 4096);
                    auto rb = rbuf.get();
                    (void)ft->f.dma_read(i * 4096, rb, 4096).then(
                            [ft, rbuf = std::move(rbuf), wbuf = std::move(wbuf)] (size_t ret) mutable {
                        BOOST_REQUIRE(ret == 4096);
                        BOOST_REQUIRE(std::equal(rbuf.get(), rbuf.get() + 4096, wbuf.get()));
                        ft->sem.signal(1);
                        ft->par.signal();
                    });
                });
            });
        }
        return ft->sem.wait(max).then([ft] () mutable {
            return ft->f.flush();
        }).then([ft] {
            return ft->f.close();
        }).then([ft] () mutable {
            delete ft;
        });
    });
  });
}

SEASTAR_TEST_CASE(parallel_write_fsync) {
    return internal::report_reactor_stalls([] {
        return tmp_dir::do_with_thread([] (tmp_dir& t) {
            // Plan: open a file and write to it like crazy. In parallel fsync() it all the time.
            auto fname = (t.get_path() / "testfile.tmp").native();
            auto sz = uint64_t(32*1024*1024);
            auto buffer_size = 32768;
            auto write_concurrency = 16;
            auto fsync_every = 1024*1024;
            auto max_write_ahead_of_fsync = 4*1024*1024; // ensures writes don't complete too quickly
            auto written = uint64_t(0);
            auto fsynced_at = uint64_t(0);

            file f = open_file_dma(fname, default_create_open_flags | open_flags::truncate).get();
            auto close_f = deferred_close(f);
            // Avoid filesystem problems with size-extending operations
            f.truncate(sz).get();

            auto fsync_semaphore = semaphore(0);
            auto may_write_condvar = condition_variable();
            auto fsync_thread = thread([&] {
                auto fsynced = uint64_t(0);
                while (fsynced < sz) {
                    fsync_semaphore.wait(fsync_every).get();
                    fsynced_at = written;
                    // Signal the condition variable now so that writes proceed
                    // in parallel with the fsync
                    may_write_condvar.broadcast();
                    f.flush().get();
                    fsynced += fsync_every;
                }
            });

            auto write_semaphore = semaphore(write_concurrency);
            while (written < sz) {
                write_semaphore.wait().get();
                may_write_condvar.wait([&] {
                    return written <= fsynced_at + max_write_ahead_of_fsync;
                }).get();
                auto buf = temporary_buffer<char>::aligned(f.memory_dma_alignment(), buffer_size);
                memset(buf.get_write(), 0, buf.size());
                // Write asynchronously, signal when done.
                (void)f.dma_write(written, buf.get(), buf.size()).then([&fsync_semaphore, &write_semaphore, buf = std::move(buf)] (size_t w) {
                    fsync_semaphore.signal(buf.size());
                    write_semaphore.signal();
                });
                written += buffer_size;
            }
            write_semaphore.wait(write_concurrency).get();

            fsync_thread.join().get();
            close_f.close_now();
            remove_file(fname).get();
        });
    }).then([] (internal::stall_report sr) {
        std::cout << "parallel_write_fsync: " << sr << "\n";
    });
}

SEASTAR_TEST_CASE(test_iov_max) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    static constexpr size_t buffer_size = 4096;
    static constexpr size_t buffer_count = IOV_MAX * 2 + 1;

    std::vector<temporary_buffer<char>> original_buffers;
    std::vector<iovec> iovecs;
    for (auto i = 0u; i < buffer_count; i++) {
        original_buffers.emplace_back(temporary_buffer<char>::aligned(buffer_size, buffer_size));
        std::fill_n(original_buffers.back().get_write(), buffer_size, char(i));
        iovecs.emplace_back(iovec { original_buffers.back().get_write(), buffer_size });
    }

    auto filename = (t.get_path() / "testfile.tmp").native();
    auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();
    auto close_f = deferred_close(f);
    size_t left = buffer_size * buffer_count;
    size_t position = 0;
    while (left) {
        auto written = f.dma_write(position, iovecs).get();
        iovecs.erase(iovecs.begin(), iovecs.begin() + written / buffer_size);
        SEASTAR_ASSERT(written % buffer_size == 0);
        position += written;
        left -= written;
    }

    BOOST_CHECK(iovecs.empty());

    std::vector<temporary_buffer<char>> read_buffers;
    for (auto i = 0u; i < buffer_count; i++) {
        read_buffers.emplace_back(temporary_buffer<char>::aligned(buffer_size, buffer_size));
        std::fill_n(read_buffers.back().get_write(), buffer_size, char(0));
        iovecs.emplace_back(iovec { read_buffers.back().get_write(), buffer_size });
    }

    left = buffer_size * buffer_count;
    position = 0;
    while (left) {
        auto read = f.dma_read(position, iovecs).get();
        iovecs.erase(iovecs.begin(), iovecs.begin() + read / buffer_size);
        SEASTAR_ASSERT(read % buffer_size == 0);
        position += read;
        left -= read;
    }

    for (auto i = 0u; i < buffer_count; i++) {
        BOOST_CHECK(std::equal(original_buffers[i].get(), original_buffers[i].get() + original_buffers[i].size(),
                               read_buffers[i].get(), read_buffers[i].get() + read_buffers[i].size()));
    }
  });
}

SEASTAR_THREAD_TEST_CASE(test_sanitize_iovecs) {
    auto buf = temporary_buffer<char>::aligned(4096, 4096);

    auto iovec_equal = [] (const iovec& a, const iovec& b) {
        return a.iov_base == b.iov_base && a.iov_len == b.iov_len;
    };

    { // Single fragment, sanitize is noop
        auto original_iovecs = std::vector<iovec> { { buf.get_write(), buf.size() } };
        auto actual_iovecs = original_iovecs;
        auto actual_length = internal::sanitize_iovecs(actual_iovecs, 4096);
        BOOST_CHECK_EQUAL(actual_length, 4096);
        BOOST_CHECK_EQUAL(actual_iovecs.size(), 1);
        BOOST_CHECK(iovec_equal(original_iovecs.back(), actual_iovecs.back()));
    }

    { // one 1024 buffer and IOV_MAX+6 buffers of 512; 4096 byte disk alignment, sanitize needs to drop buffers
        auto original_iovecs = std::vector<iovec>{};
        for (auto i = 0u; i < IOV_MAX + 7; i++) {
            original_iovecs.emplace_back(iovec { buf.get_write(), i == 0 ? 1024u : 512u });
        }
        auto actual_iovecs = original_iovecs;
        auto actual_length = internal::sanitize_iovecs(actual_iovecs, 4096);
        BOOST_CHECK_EQUAL(actual_length, 512 * IOV_MAX);
        BOOST_CHECK_EQUAL(actual_iovecs.size(), IOV_MAX - 1);

        original_iovecs.resize(IOV_MAX - 1);
        BOOST_CHECK(std::equal(original_iovecs.begin(), original_iovecs.end(),
                               actual_iovecs.begin(), actual_iovecs.end(), iovec_equal));
    }

    { // IOV_MAX-1 buffers of 512, one 1024 buffer, and 6 512 buffers; 4096 byte disk alignment, sanitize needs to drop and trim buffers
        auto original_iovecs = std::vector<iovec>{};
        for (auto i = 0u; i < IOV_MAX + 7; i++) {
            original_iovecs.emplace_back(iovec { buf.get_write(), i == (IOV_MAX - 1) ? 1024u : 512u });
        }
        auto actual_iovecs = original_iovecs;
        auto actual_length = internal::sanitize_iovecs(actual_iovecs, 4096);
        BOOST_CHECK_EQUAL(actual_length, 512 * IOV_MAX);
        BOOST_CHECK_EQUAL(actual_iovecs.size(), IOV_MAX);

        original_iovecs.resize(IOV_MAX);
        original_iovecs.back().iov_len = 512;
        BOOST_CHECK(std::equal(original_iovecs.begin(), original_iovecs.end(),
                               actual_iovecs.begin(), actual_iovecs.end(), iovec_equal));
    }

    { // IOV_MAX+8 buffers of 512; 4096 byte disk alignment, sanitize needs to drop buffers
        auto original_iovecs = std::vector<iovec>{};
        for (auto i = 0u; i < IOV_MAX + 8; i++) {
            original_iovecs.emplace_back(iovec { buf.get_write(), 512 });
        }
        auto actual_iovecs = original_iovecs;
        auto actual_length = internal::sanitize_iovecs(actual_iovecs, 4096);
        BOOST_CHECK_EQUAL(actual_length, 512 * IOV_MAX);
        BOOST_CHECK_EQUAL(actual_iovecs.size(), IOV_MAX);

        original_iovecs.resize(IOV_MAX);
        BOOST_CHECK(std::equal(original_iovecs.begin(), original_iovecs.end(),
                               actual_iovecs.begin(), actual_iovecs.end(), iovec_equal));
    }
}

SEASTAR_TEST_CASE(test_chmod) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    auto oflags = open_flags::rw | open_flags::create;
    sstring filename = (t.get_path() / "testfile.tmp").native();
    if (file_exists(filename).get()) {
        remove_file(filename).get();
    }

    auto orig_umask = umask(0);

    // test default_file_permissions
    auto f = open_file_dma(filename, oflags).get();
    f.close().get();
    auto sd = file_stat(filename).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_file_permissions));

    // test chmod with new_permissions
    auto new_permissions = file_permissions::user_read | file_permissions::group_read | file_permissions::others_read;
    BOOST_REQUIRE(new_permissions != file_permissions::default_file_permissions);
    BOOST_REQUIRE(file_exists(filename).get());
    chmod(filename, new_permissions).get();
    sd = file_stat(filename).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(new_permissions));
    remove_file(filename).get();

    umask(orig_umask);
  });
}

SEASTAR_TEST_CASE(test_open_file_dma_permissions) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    auto oflags = open_flags::rw | open_flags::create;
    sstring filename = (t.get_path() / "testfile.tmp").native();
    if (file_exists(filename).get()) {
        remove_file(filename).get();
    }

    auto orig_umask = umask(0);

    // test default_file_permissions
    auto f = open_file_dma(filename, oflags).get();
    f.close().get();
    auto sd = file_stat(filename).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_file_permissions));
    remove_file(filename).get();

    // test options.create_permissions
    auto options = file_open_options();
    options.create_permissions = file_permissions::user_read | file_permissions::group_read | file_permissions::others_read;
    BOOST_REQUIRE(options.create_permissions != file_permissions::default_file_permissions);
    f = open_file_dma(filename, oflags, options).get();
    f.close().get();
    sd = file_stat(filename).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(options.create_permissions));
    remove_file(filename).get();

    umask(orig_umask);
  });
}

SEASTAR_TEST_CASE(test_make_directory_permissions) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    sstring dirname = (t.get_path() / "testdir.tmp").native();
    auto orig_umask = umask(0);

    // test default_dir_permissions with make_directory
    make_directory(dirname).get();
    auto sd = file_stat(dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_dir_permissions));
    remove_file(dirname).get();

    // test make_directory
    auto create_permissions = file_permissions::user_read | file_permissions::group_read | file_permissions::others_read;
    BOOST_REQUIRE(create_permissions != file_permissions::default_dir_permissions);
    make_directory(dirname, create_permissions).get();
    sd = file_stat(dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(create_permissions));
    remove_file(dirname).get();

    umask(orig_umask);
  });
}

SEASTAR_TEST_CASE(test_touch_directory_permissions) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    sstring dirname = (t.get_path() / "testdir.tmp").native();
    auto orig_umask = umask(0);

    // test default_dir_permissions with touch_directory
    touch_directory(dirname).get();
    auto sd = file_stat(dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_dir_permissions));
    remove_file(dirname).get();

    // test touch_directory, dir creation
    auto create_permissions = file_permissions::user_read | file_permissions::group_read | file_permissions::others_read;
    BOOST_REQUIRE(create_permissions != file_permissions::default_dir_permissions);
    BOOST_REQUIRE(!file_exists(dirname).get());
    touch_directory(dirname, create_permissions).get();
    sd = file_stat(dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(create_permissions));

    // test touch_directory of existing dir, dir mode need not change
    BOOST_REQUIRE(file_exists(dirname).get());
    touch_directory(dirname, file_permissions::default_dir_permissions).get();
    sd = file_stat(dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(create_permissions));
    remove_file(dirname).get();

    umask(orig_umask);
  });
}

SEASTAR_TEST_CASE(test_recursive_touch_directory_permissions) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    sstring base_dirname = (t.get_path() / "testbasedir.tmp").native();
    sstring dirpath = base_dirname + "/" + "testsubdir.tmp";
    if (file_exists(dirpath).get()) {
        remove_file(dirpath).get();
    }
    if (file_exists(base_dirname).get()) {
        remove_file(base_dirname).get();
    }

    auto orig_umask = umask(0);

    // test default_dir_permissions with recursive_touch_directory
    recursive_touch_directory(dirpath).get();
    auto sd = file_stat(base_dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_dir_permissions));
    sd = file_stat(dirpath).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_dir_permissions));
    remove_file(dirpath).get();

    // test recursive_touch_directory, dir creation
    auto create_permissions = file_permissions::user_read | file_permissions::group_read | file_permissions::others_read;
    BOOST_REQUIRE(create_permissions != file_permissions::default_dir_permissions);
    BOOST_REQUIRE(file_exists(base_dirname).get());
    BOOST_REQUIRE(!file_exists(dirpath).get());
    recursive_touch_directory(dirpath, create_permissions).get();
    sd = file_stat(base_dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_dir_permissions));
    sd = file_stat(dirpath).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(create_permissions));

    // test recursive_touch_directory of existing dir, dir mode need not change
    BOOST_REQUIRE(file_exists(dirpath).get());
    recursive_touch_directory(dirpath, file_permissions::default_dir_permissions).get();
    sd = file_stat(base_dirname).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_dir_permissions));
    sd = file_stat(dirpath).get();
    BOOST_CHECK_EQUAL(sd.mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(create_permissions));
    remove_file(dirpath).get();
    remove_file(base_dirname).get();

    umask(orig_umask);
  });
}

SEASTAR_TEST_CASE(test_file_stat_method) {
  return tmp_dir::do_with_thread([] (tmp_dir& t) {
    auto oflags = open_flags::rw | open_flags::create;
    sstring filename = (t.get_path() / "testfile.tmp").native();

    auto orig_umask = umask(0);

    auto f = open_file_dma(filename, oflags).get();
    auto close_f = deferred_close(f);
    auto st = f.stat().get();
    BOOST_CHECK_EQUAL(st.st_mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_file_permissions));

    umask(orig_umask);
  });
}

SEASTAR_TEST_CASE(test_dir_statat_method) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create;
        auto path = t.get_path();
        const char* filename = "testfile.tmp";

        // Create file in tmp dir
        auto orig_umask = umask(0);

        auto f = open_file_dma((path / filename).native(), oflags).get();
        auto close_f = deferred_close(f);
        size_t buffer_size = 4096;
        auto buf = temporary_buffer<char>::aligned(f.memory_dma_alignment(), buffer_size);
        memset(buf.get_write(), 0, buf.size());
        auto written = f.dma_write(0, buf.get(), buf.size()).get();
        BOOST_REQUIRE_EQUAL(written, buffer_size);
        close_f.close_now();

        // Open dir and get the file stat using statat
        auto dir = open_directory(path.native()).get();
        auto close_dir = deferred_close(dir);

        auto file_st = dir.statat(filename).get();
        BOOST_REQUIRE_EQUAL(file_st.st_size, buffer_size);

        const char* linkname = "test_link.tmp";
        auto rc = ::symlink((path / filename).c_str(), (path / linkname).c_str());
        BOOST_REQUIRE_EQUAL(rc, 0);

        auto link_st = dir.statat(linkname, AT_SYMLINK_NOFOLLOW).get();
        BOOST_REQUIRE_NE(link_st.st_ino, file_st.st_ino);

        // Default flags are expected to follow symlinks
        auto st = dir.statat(linkname).get();
        BOOST_REQUIRE_EQUAL(st.st_ino, file_st.st_ino);

        // Test non-existing file resolving into exception
        BOOST_REQUIRE_EXCEPTION(dir.statat("no-such-file").get(), std::system_error, [] (auto& ex) {
            return ex.code() == std::error_code(ENOENT, std::system_category());
        });

        umask(orig_umask);
    });
}

SEASTAR_TEST_CASE(test_file_write_lifetime_method) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create;
        sstring filename = (t.get_path() / "testfile.tmp").native();

        auto f1 = open_file_dma(filename, oflags).get();
        auto close_f1 = deferred_close(f1);
        auto f2 = open_file_dma(filename, oflags).get();
        auto close_f2 = deferred_close(f2);

        // Write life time hint values
        std::vector<uint64_t> hint_set = {RWF_WRITE_LIFE_NOT_SET,
                                                RWH_WRITE_LIFE_NONE,
                                                RWH_WRITE_LIFE_SHORT,
                                                RWH_WRITE_LIFE_MEDIUM,
                                                RWH_WRITE_LIFE_LONG,
                                                RWH_WRITE_LIFE_EXTREME};

        for (auto i = 0ul; i < hint_set.size(); ++i) {
            auto hint = hint_set[i];

            // Set and verify the lifetime hint of the inode
            f1.set_inode_lifetime_hint(hint).get();
            auto o_hint1 = f1.get_inode_lifetime_hint().get();
            BOOST_CHECK_EQUAL(hint, o_hint1);
        }

        // Perform invalid ops
        uint64_t hint = RWH_WRITE_LIFE_EXTREME + 1;
        BOOST_REQUIRE_THROW(f1.set_inode_lifetime_hint(hint).get(), std::system_error);
    });
}

SEASTAR_TEST_CASE(test_file_fcntl) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create;
        sstring filename = (t.get_path() / "testfile.tmp").native();

        auto f = open_file_dma(filename, oflags).get();
        auto close_f = deferred_close(f);

        // Set and verify a lease value
        auto lease = F_WRLCK;
        BOOST_REQUIRE(!f.fcntl(F_SETLEASE, lease).get());
        auto o_lease = f.fcntl(F_GETLEASE).get();
        BOOST_CHECK_EQUAL(lease, o_lease);

        // Use _short version and test the same
        o_lease = f.fcntl_short(F_GETLEASE).get();
        BOOST_CHECK_EQUAL(lease, o_lease);

        // Perform invalid ops
        BOOST_REQUIRE_THROW(f.fcntl(F_SETLEASE, (uintptr_t)~0ul).get(), std::system_error);
        BOOST_REQUIRE_THROW(f.fcntl_short(F_SETLEASE, (uintptr_t)~0ul).get(), std::system_error);
    });
}

SEASTAR_TEST_CASE(test_file_ioctl) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create;
        sstring filename = (t.get_path() / "testfile.tmp").native();
        uint64_t block_size = 0;

        auto f = open_file_dma(filename, oflags).get();
        auto close_f = deferred_close(f);

        // Issueing an FS ioctl which is applicable on regular files
        // and can be executed as normal user
        try {
            BOOST_REQUIRE(!f.ioctl(FIGETBSZ, &block_size).get());
            BOOST_REQUIRE(block_size != 0);

            // Use _short version and test the same
            BOOST_REQUIRE(!f.ioctl_short(FIGETBSZ, &block_size).get());
            BOOST_REQUIRE(block_size != 0);
        } catch (std::system_error& e) {
            // anon_bdev filesystems do not support FIGETBSZ, and return EINVAL
            BOOST_REQUIRE_EQUAL(e.code().value(), EINVAL);
        }

        // Perform invalid ops
        BOOST_REQUIRE_THROW(f.ioctl(FIGETBSZ, 0ul).get(), std::system_error);
        BOOST_REQUIRE_THROW(f.ioctl_short(FIGETBSZ, 0ul).get(), std::system_error);
    });
}

class test_layered_file : public layered_file_impl {
public:
    explicit test_layered_file(file f) : layered_file_impl(std::move(f)) {}
    virtual future<size_t> write_dma(uint64_t pos, const void* buffer, size_t len, io_intent*) override {
        abort();
    }
    virtual future<size_t> write_dma(uint64_t pos, std::vector<iovec> iov, io_intent*) override {
        abort();
    }
    virtual future<size_t> read_dma(uint64_t pos, void* buffer, size_t len, io_intent*) override {
        abort();
    }
    virtual future<size_t> read_dma(uint64_t pos, std::vector<iovec> iov, io_intent*) override {
        abort();
    }
    virtual future<> flush(void) override {
        abort();
    }
    virtual future<struct stat> stat(void) override {
        abort();
    }
    virtual future<struct stat> statat(std::string_view, int) override {
        abort();
    }
    virtual future<> truncate(uint64_t length) override {
        abort();
    }
    virtual future<> discard(uint64_t offset, uint64_t length) override {
        abort();
    }
    virtual future<> allocate(uint64_t position, uint64_t length) override {
        abort();
    }
    virtual future<uint64_t> size(void) override {
        abort();
    }
    virtual future<> close() override {
        abort();
    }
    virtual std::unique_ptr<file_handle_impl> dup() override {
        abort();
    }
    virtual subscription<directory_entry> list_directory(std::function<future<> (directory_entry de)> next) override {
        abort();
    }
    virtual future<temporary_buffer<uint8_t>> dma_read_bulk(uint64_t offset, size_t range_size, io_intent*) override {
        abort();
    }
};

SEASTAR_TEST_CASE(test_underlying_file) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create;
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, oflags).get();
        auto close_f = deferred_close(f);
        auto lf = file(make_shared<test_layered_file>(f));
        BOOST_CHECK_EQUAL(f.memory_dma_alignment(), lf.memory_dma_alignment());
        BOOST_CHECK_EQUAL(f.disk_read_dma_alignment(), lf.disk_read_dma_alignment());
        BOOST_CHECK_EQUAL(f.disk_write_dma_alignment(), lf.disk_write_dma_alignment());
    });
}

// Run with TMPDIR on a reflink-capable filesystem (XFS with reflink=1, btrfs) to
// exercise the clone path; elsewhere (e.g. tmpfs) only the unsupported path is tested.
SEASTAR_TEST_CASE(test_file_clone_range) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto is_unsupported = [] (const std::system_error& e) {
            auto v = e.code().value();
            return v == EOPNOTSUPP || v == EXDEV || v == EINVAL;
        };
        auto expect_errno = [] (int expected) {
            return [expected] (const std::system_error& e) { return e.code().value() == expected; };
        };

        auto oflags = open_flags::rw | open_flags::create | open_flags::truncate;
        auto src = open_file_dma((t.get_path() / "src").native(), oflags).get();
        auto close_src = deferred_close(src);
        auto dst = open_file_dma((t.get_path() / "dst").native(), oflags).get();
        auto close_dst = deferred_close(dst);

        // Non-posix files can't take part, whatever the filesystem.
        auto layered = file(make_shared<test_layered_file>(src));
        BOOST_REQUIRE_EXCEPTION(dst.clone_range(layered, 0, 0, 0).get(), std::system_error, expect_errno(EXDEV));
        BOOST_REQUIRE_EXCEPTION(layered.clone_range(dst, 0, 0, 0).get(), std::system_error, expect_errno(EOPNOTSUPP));

        // Cloning a file into itself is rejected, also through a copy of the file object.
        BOOST_REQUIRE_EXCEPTION(dst.clone_range(dst, 0, 0, 0).get(), std::system_error, expect_errno(EINVAL));
        auto dst_copy = dst;
        BOOST_REQUIRE_EXCEPTION(dst.clone_range(dst_copy, 0, 0, 0).get(), std::system_error, expect_errno(EINVAL));

        // Use the filesystem block size as the clone granularity; it's at least the DMA alignment.
        const uint64_t bs = std::max<uint64_t>(src.stat().get().st_blksize, src.disk_write_dma_alignment());
        constexpr size_t nr_blocks = 4;
        constexpr uint64_t tail = 100;
        auto wbuf = allocate_aligned_buffer<char>(nr_blocks * bs, src.memory_dma_alignment());
        for (size_t i = 0; i < nr_blocks * bs; ++i) {
            wbuf[i] = char(i * 7 + i / bs);
        }
        BOOST_REQUIRE_EQUAL(src.dma_write(0, wbuf.get(), nr_blocks * bs).get(), nr_blocks * bs);
        // Make the source end mid-block, to test cloning an unaligned tail.
        const uint64_t src_size = (nr_blocks - 1) * bs + tail;
        src.truncate(src_size).get();
        src.flush().get();
        std::string_view expected(wbuf.get(), src_size);

        auto read_dst = [&] (uint64_t pos, uint64_t len) {
            auto buf = dst.dma_read<char>(pos, len).get();
            return std::string(buf.get(), buf.size());
        };

        // Share block 1 of src as block 0 of dst.
        try {
            dst.clone_range(src, bs, bs, 0).get();
        } catch (const std::system_error& e) {
            if (!is_unsupported(e)) {
                throw;
            }
            BOOST_TEST_MESSAGE(fmt::format("clone_range not supported in {}: {}; skipping", t.get_path().native(), e.what()));
            return;
        }
        BOOST_TEST_MESSAGE(fmt::format("clone_range supported in {}", t.get_path().native()));
        BOOST_REQUIRE_EQUAL(dst.size().get(), bs);
        BOOST_REQUIRE(read_dst(0, bs) == expected.substr(bs, bs));

        // Length 0 shares up to the (unaligned) end of src; dst grows to match.
        dst.clone_range(src, 2 * bs, 0, bs).get();
        BOOST_REQUIRE_EQUAL(dst.size().get(), bs + (src_size - 2 * bs));
        BOOST_REQUIRE_EQUAL(dst.stat().get().st_size, bs + (src_size - 2 * bs));
        BOOST_REQUIRE(read_dst(0, 3 * bs) == expected.substr(bs, src_size - bs));

        // Misaligned ranges are rejected.
        BOOST_REQUIRE_EXCEPTION(dst.clone_range(src, 1, bs, 0).get(), std::system_error, expect_errno(EINVAL));

        // Writes to the clone don't leak into the source.
        auto zeros = allocate_aligned_buffer<char>(bs, dst.memory_dma_alignment());
        std::fill_n(zeros.get(), bs, 0);
        BOOST_REQUIRE_EQUAL(dst.dma_write(0, zeros.get(), bs).get(), bs);
        auto sbuf = src.dma_read<char>(bs, bs).get();
        BOOST_REQUIRE(std::string_view(sbuf.get(), sbuf.size()) == expected.substr(bs, bs));
        BOOST_REQUIRE(read_dst(0, bs) == std::string(bs, '\0'));

        // An empty range (src_offset at the end of src) clones nothing and leaves dst alone.
        auto dst_size = dst.size().get();
        dst.clone_range(src, src_size, 0, dst_size + bs).get();
        BOOST_REQUIRE_EQUAL(dst.size().get(), dst_size);
        BOOST_REQUIRE_EQUAL(dst.stat().get().st_size, dst_size);

        // Length 0 stops at the logical end of a source with a speculative (sloppy size)
        // extension, rather than at the larger size the kernel sees.
        file_open_options sloppy_opts;
        sloppy_opts.sloppy_size = true;
        sloppy_opts.sloppy_size_hint = 16 * bs;
        auto sloppy = open_file_dma((t.get_path() / "sloppy").native(), oflags, sloppy_opts).get();
        auto close_sloppy = deferred_close(sloppy);
        BOOST_REQUIRE_EQUAL(sloppy.dma_write(0, wbuf.get(), bs).get(), bs);
        BOOST_REQUIRE_EQUAL(sloppy.size().get(), bs);
        auto dst2 = open_file_dma((t.get_path() / "dst2").native(), oflags).get();
        auto close_dst2 = deferred_close(dst2);
        dst2.clone_range(sloppy, 0, 0, 0).get();
        BOOST_REQUIRE_EQUAL(dst2.size().get(), bs);
        // An explicit range past the logical end is rejected, though the kernel sees a larger file.
        BOOST_REQUIRE_EXCEPTION(dst2.clone_range(sloppy, 0, 2 * bs, 0).get(), std::system_error, expect_errno(EINVAL));
        BOOST_REQUIRE_EQUAL(dst2.size().get(), bs);
        dst2.flush().get();
        BOOST_REQUIRE_EQUAL(dst2.stat().get().st_size, bs);

        // The source's own size-changing operations (here, flush() trimming the speculative
        // extension) wait for a clone from it, rather than truncating under it.
        auto kernel_size = [&] (const char* name) {
            struct stat st;
            BOOST_REQUIRE_EQUAL(::stat((t.get_path() / name).c_str(), &st), 0);
            return uint64_t(st.st_size);
        };
        BOOST_REQUIRE_GT(kernel_size("sloppy"), bs);
        auto clone_fut = dst2.clone_range(sloppy, 0, bs, bs);
        auto flush_fut = sloppy.flush();
        // Both queues were idle, so the clone was dispatched before clone_range() returned,
        // and without yielding it is still running: the flush must not have trimmed yet.
        BOOST_REQUIRE_GT(kernel_size("sloppy"), bs);
        flush_fut.get();
        clone_fut.get();
        BOOST_REQUIRE_EQUAL(sloppy.stat().get().st_size, bs);
        BOOST_REQUIRE_EQUAL(dst2.size().get(), 2 * bs);
    });
}

SEASTAR_TEST_CASE(test_file_stat_method_with_file) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create | open_flags::truncate;
        sstring filename = (t.get_path() / "testfile.tmp").native();
        file ref;

        auto orig_umask = umask(0);

        auto st = with_file(open_file_dma(filename, oflags), [&ref] (file& f) {
            // make a copy of f to verify f is auto-closed when `with_file` returns.
            ref = f;
            return f.stat();
        }).get();
        BOOST_CHECK_EQUAL(st.st_mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_file_permissions));

        // verify that the file was auto-closed
        BOOST_REQUIRE_THROW(ref.stat().get(), std::system_error);

        umask(orig_umask);
    });
}

SEASTAR_TEST_CASE(test_open_error_with_file) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto open_file = [&t] (bool do_open) {
            auto oflags = open_flags::ro;
            sstring filename = (t.get_path() / "testfile.tmp").native();
            if (do_open) {
                return open_file_dma(filename, oflags);
            } else {
                throw std::runtime_error("expected exception");
            }
        };
        bool got_exception = false;

        BOOST_REQUIRE_NO_THROW(with_file(open_file(true), [] (file& f) {
                BOOST_REQUIRE(false);
            }).handle_exception_type([&got_exception] (const std::system_error& e) {
                got_exception = true;
                BOOST_REQUIRE(e.code().value() == ENOENT);
            }).get());
        BOOST_REQUIRE(got_exception);

        got_exception = false;
        BOOST_REQUIRE_THROW(with_file(open_file(false), [] (file& f) {
                BOOST_REQUIRE(false);
            }).handle_exception_type([&got_exception] (const std::runtime_error& e) {
                got_exception = true;
            }).get(), std::runtime_error);
        BOOST_REQUIRE(!got_exception);
    });
}

SEASTAR_TEST_CASE(test_with_file_close_on_failure) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create | open_flags::truncate;
        sstring filename = (t.get_path() / "testfile.tmp").native();

        auto orig_umask = umask(0);

        // error-free case
        auto ref = with_file_close_on_failure(open_file_dma(filename, oflags), [] (file& f) {
            return f;
        }).get();
        auto st = ref.stat().get();
        ref.close().get();
        BOOST_CHECK_EQUAL(st.st_mode & static_cast<mode_t>(file_permissions::all_permissions), static_cast<mode_t>(file_permissions::default_file_permissions));

        // close-on-error case
        BOOST_REQUIRE_THROW(with_file_close_on_failure(open_file_dma(filename, oflags), [&ref] (file& f) {
            ref = f;
            throw std::runtime_error("expected exception");
        }).get(), std::runtime_error);

        // verify that file was auto-closed on error
        BOOST_REQUIRE_THROW(ref.stat().get(), std::system_error);

        umask(orig_umask);
    });
}

SEASTAR_TEST_CASE(test_nowait_flag_correctness) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto oflags = open_flags::rw | open_flags::create;
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto is_tmpfs = [&] (sstring filename) {
            struct ::statfs buf;
            int fd = ::open(filename.c_str(), static_cast<int>(open_flags::ro));
            SEASTAR_ASSERT(fd != -1);
            auto r = ::fstatfs(fd, &buf);
            if (r == -1) {
                return false;
            }
            return buf.f_type == internal::fs_magic::tmpfs;
        };

        if (!seastar::reactor::test::linux_aio_nowait()) {
            BOOST_TEST_WARN(0, "Skipping this test because RWF_NOWAIT is not supported by the system");
            return;
        }

        auto f = open_file_dma(filename, oflags).get();
        auto close_f = deferred_close(f);

        if (is_tmpfs(filename)) {
            BOOST_TEST_WARN(0, "Skipping this test because TMPFS was detected, and RWF_NOWAIT is only supported by disk-based FSes");
            return;
        }

        for (auto i = 0; i < 10; i++) {
            auto wbuf = allocate_aligned_buffer<unsigned char>(4096, 4096);
            std::fill(wbuf.get(), wbuf.get() + 4096, i);
            auto wb = wbuf.get();
            f.dma_write(i * 4096, wb, 4096).get();
            f.flush().get();
        }
    });
}

SEASTAR_TEST_CASE(test_destruct_just_constructed_append_challenged_file) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto oflags = open_flags::rw | open_flags::create;
        auto f = open_file_dma(filename, oflags).get();
    });
}

SEASTAR_TEST_CASE(test_destruct_just_constructed_append_challenged_file_with_sloppy_size) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto oflags = open_flags::rw | open_flags::create;
        file_open_options opt;
        opt.sloppy_size = true;
        auto f = open_file_dma(filename, oflags, opt).get();
    });
}

SEASTAR_TEST_CASE(test_destruct_append_challenged_file_after_write) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto buf = allocate_aligned_buffer<unsigned char>(4096, 4096);
        std::fill(buf.get(), buf.get() + 4096, 0);

        auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();
        f.dma_write(0, buf.get(), 4096).get();
    });
}

SEASTAR_TEST_CASE(test_destruct_append_challenged_file_after_read) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto buf = allocate_aligned_buffer<unsigned char>(4096, 4096);
        std::fill(buf.get(), buf.get() + 4096, 0);

        auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();
        f.dma_write(0, buf.get(), 4096).get();
        f.flush().get();
        f.close().get();

        f = open_file_dma(filename, open_flags::rw).get();
        f.dma_read(0, buf.get(), 4096).get();
    });
}

SEASTAR_TEST_CASE(test_dma_iovec) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        static constexpr size_t alignment = 4096;
        auto wbuf = allocate_aligned_buffer<char>(alignment, alignment);
        size_t size = 1234;
        std::fill_n(wbuf.get(), alignment, char(0));
        std::fill_n(wbuf.get(), size, char(42));
        std::vector<iovec> iovecs;

        auto filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();
        iovecs.push_back(iovec{ wbuf.get(), alignment });
        auto count = f.dma_write(0, iovecs).get();
        BOOST_REQUIRE_EQUAL(count, alignment);
        f.truncate(size).get();
        f.close().get();

        auto rbuf = allocate_aligned_buffer<char>(alignment, alignment);

        // this tests the posix_file_impl
        f = open_file_dma(filename, open_flags::ro).get();
        std::fill_n(rbuf.get(), alignment, char(0));
        iovecs.clear();
        iovecs.push_back(iovec{ rbuf.get(), alignment });
        count = f.dma_read(0, iovecs).get();
        BOOST_REQUIRE_EQUAL(count, size);

        BOOST_REQUIRE(std::equal(wbuf.get(), wbuf.get() + alignment, rbuf.get(), rbuf.get() + alignment));

        // this tests the append_challenged_posix_file_impl
        f = open_file_dma(filename, open_flags::rw).get();
        std::fill_n(rbuf.get(), alignment, char(0));
        iovecs.clear();
        iovecs.push_back(iovec{ rbuf.get(), alignment });
        count = f.dma_read(0, iovecs).get();
        BOOST_REQUIRE_EQUAL(count, size);

        BOOST_REQUIRE(std::equal(wbuf.get(), wbuf.get() + alignment, rbuf.get(), rbuf.get() + alignment));
    });
}

SEASTAR_TEST_CASE(test_dma_iovec_clips_at_logical_eof) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        file_open_options options;
        options.sloppy_size = true;
        options.sloppy_size_hint = 128 * 1024;
        auto filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, open_flags::rw | open_flags::create, options).get();
        auto close_f = deferred_close(f);
        const auto alignment = std::max(f.disk_read_dma_alignment(), f.disk_write_dma_alignment());
        auto wbuf = allocate_aligned_buffer<char>(2 * alignment, f.memory_dma_alignment());
        std::fill_n(wbuf.get(), 2 * alignment, char(42));
        BOOST_REQUIRE_EQUAL(f.dma_write(0, wbuf.get(), 2 * alignment).get(), 2 * alignment);
        if (fs::file_size(filename) <= 2 * alignment) {
            BOOST_TEST_WARN(0, "Skipping this test because the filesystem did not extend the physical file past logical EOF");
            return;
        }
        auto rbuf = allocate_aligned_buffer<char>(5 * alignment, f.memory_dma_alignment());

        // The physical file is larger than the logical EOF.
        std::vector<iovec> crossing = {
            {rbuf.get(), alignment}, {rbuf.get() + alignment, 4 * alignment}
        };
        BOOST_REQUIRE_EQUAL(f.dma_read(0, crossing).get(), 2 * alignment);
        BOOST_REQUIRE(std::equal(wbuf.get(), wbuf.get() + 2 * alignment, rbuf.get()));

        std::vector<iovec> at_boundary = {
            {rbuf.get(), 2 * alignment}, {rbuf.get() + 2 * alignment, alignment}
        };
        BOOST_REQUIRE_EQUAL(f.dma_read(0, at_boundary).get(), 2 * alignment);
        BOOST_REQUIRE_EQUAL(f.dma_read(alignment, crossing).get(), alignment);
    });
}

SEASTAR_TEST_CASE(test_intent) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();
        auto buf = allocate_aligned_buffer<unsigned char>(1024, 1024);
        std::fill(buf.get(), buf.get() + 1024, 'a');
        f.dma_write(0, buf.get(), 1024).get();
        std::fill(buf.get(), buf.get() + 1024, 'b');
        io_intent intent;
        auto f1 = f.dma_write(0, buf.get(), 512);
        auto f2 = f.dma_write(512, buf.get(), 512, &intent);
        intent.cancel();

        bool cancelled = false;
        f1.get();
        try {
            f2.get();
        } catch (cancelled_error& ex) {
            cancelled = true;
        }
        auto rbuf = allocate_aligned_buffer<unsigned char>(1024, 1024);
        f.dma_read(0, rbuf.get(), 1024).get();
        BOOST_REQUIRE(rbuf.get()[0] == 'b');
        if (cancelled) {
            BOOST_REQUIRE(rbuf.get()[512] == 'a');
        } else {
            // The file::dma_write doesn't preemt, but if it
            // suddenly will, the 2nd write will pass before
            // the intent would be cancelled
            BOOST_TEST_WARN(0, "Write won the race with cancellation");
            BOOST_REQUIRE(rbuf.get()[512] == 'b');
        }
    });
}

SEASTAR_TEST_CASE(parallel_overwrite) {
    // Avoid /tmp for tmp_dir, since it can be tmpfs
    return tmp_dir::do_with("XXXXXXXX.tmp", [] (tmp_dir& t) {
        return async([&] {
            // Check that overwrites at disk_overwrite_dma_alignment() do not cause stalls. First,
            // create a file.
            auto fname = (t.get_path() / "testfile.tmp").native();
            auto sz = uint64_t(1*1024*1024);
            auto buffer_size = 128*1024;

            file f = open_file_dma(fname, open_flags::rw | open_flags::create | open_flags::truncate).get();
            // Avoid filesystem problems with size-extending operations
            f.truncate(sz).get();
            auto buf = allocate_aligned_buffer<unsigned char>(buffer_size, f.memory_dma_alignment());
            for (uint64_t offset = 0; offset < sz; offset += buffer_size) {
                f.dma_write(offset, buf.get(), buffer_size).get();
            }

            auto random_engine = testing::local_random_engine;
            auto dist = std::uniform_int_distribution(uint64_t(0), sz-1);
            auto offsets  = std::vector<uint64_t>();
            std::generate_n(std::back_insert_iterator(offsets), 5000, [&] { return align_down(dist(random_engine), f.disk_overwrite_dma_alignment()); });
            auto stall_report = internal::report_reactor_stalls([&] {
                return max_concurrent_for_each(offsets, 10, [&] (uint64_t offset) {
                    return f.dma_write(offset, buf.get(), f.disk_overwrite_dma_alignment()).discard_result();
                });
            }).get();
            std::cout << "parallel_overwrite: " << stall_report << " (overwrite dma alignment " << f.disk_overwrite_dma_alignment() << ")\n";

            f.close().get();
            remove_file(fname).get();
        });
    });
}

SEASTAR_TEST_CASE(test_oversized_io_works) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename = (t.get_path() / "testfile.tmp").native();
        auto f = open_file_dma(filename, open_flags::rw | open_flags::create).get();

        size_t max_write = f.disk_write_max_length();
        size_t max_read = f.disk_read_max_length();
        size_t buf_size = std::max(max_write, max_read) + 4096;

        auto buf = allocate_aligned_buffer<unsigned char>(buf_size, 4096);
        std::fill(buf.get(), buf.get() + buf_size, 'a');

        f.dma_write(0, buf.get(), buf_size).get();
        f.flush().get();
        f.close().get();

        std::fill(buf.get(), buf.get() + buf_size, 'b');
        f = open_file_dma(filename, open_flags::rw).get();
        f.dma_read(0, buf.get(), buf_size).get();

        BOOST_REQUIRE((size_t)std::count_if(buf.get(), buf.get() + buf_size, [](auto x) { return x == 'a'; }) == buf_size);
    });
}

SEASTAR_TEST_CASE(test_file_system_space) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        const auto& name = t.get_path().native();
        auto st = engine().statvfs(name).get();
        auto si = file_system_space(name).get();

        BOOST_REQUIRE_EQUAL(st.f_blocks * st.f_frsize, si.capacity);
        BOOST_REQUIRE_LE(si.free, si.capacity);
        BOOST_REQUIRE_LE(si.available, si.capacity);
        BOOST_REQUIRE_LE(si.available, si.free);
    });
}

// When std::filesystem::space() fails, it doesn't return -1 and set errno
// like a system call: it reports the error in its error_code argument, and
// returns a space_info filled with -1. Check that file_system_space() of a
// path which doesn't exist fails, instead of returning those values.
// The name is passed as a temporary string, which is destroyed before
// file_system_space() resolves, to check that the error still names the
// path.
SEASTAR_TEST_CASE(test_file_system_space_missing_path) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto name = (t.get_path() / "missing").native();
        auto f = file_system_space(std::string(name));
        BOOST_REQUIRE_EXCEPTION(f.get(), std::filesystem::filesystem_error, [&] (const std::filesystem::filesystem_error& e) {
            return e.path1() == name;
        });
    });
}

#include "../src/core/file-impl.hh"

namespace seastar::testing {
class append_challenged_posix_file_test {
    const unsigned _max_appends;
    const bool _fsync_is_exclusive;
    file_desc _fd;
    shared_ptr<append_challenged_posix_file_impl> _file;
    static constexpr size_t _block_size = 1024;
    uint64_t _pos = 0;
    unsigned _appends = 0;
    unsigned _writes = 0;
    unsigned _flushes = 0;
    using opcode = append_challenged_posix_file_impl::opcode;

    struct req {
        unsigned& counter;
        uint64_t pos;
        promise<> complete;
        req(unsigned& c, uint64_t p = 0) noexcept : counter(c), pos(p), complete() {
            counter++;
        }
    };

    std::deque<req> _queue;

public:
    append_challenged_posix_file_test(tmp_dir& t, unsigned append_concurrency, bool fsync_is_exclusive)
        : _max_appends(append_concurrency)
        , _fsync_is_exclusive(fsync_is_exclusive)
        , _fd(file_desc::open((t.get_path() / "testfile.tmp").native(), O_RDWR | O_CREAT | O_TRUNC, 0600))
        , _file(seastar::testing::make_append_challenged_posix_file(_fd, _max_appends, _fsync_is_exclusive, {}))
    {
    }

    future<> flush() {
        return _file->enqueue(opcode::flush, 0, 0, [this] {
            if (_fsync_is_exclusive) {
                BOOST_CHECK_EQUAL(_writes, 0);
            }
            _queue.emplace_back(_flushes);
            return _queue.back().complete.get_future();
        });
    }

    future<> write_one() {
        auto pos = _pos;
        _pos += _block_size;
        return _file->enqueue(opcode::write, pos, _block_size, [this, pos] {
            uint64_t fsize = _fd.size();
            if (pos + _block_size > fsize) {
                _appends++;
                BOOST_CHECK_LE(_appends, _max_appends);
            }
            if (_fsync_is_exclusive) {
                BOOST_CHECK_EQUAL(_flushes, 0);
            }
            _queue.emplace_back(_writes, pos);
            return _queue.back().complete.get_future();
        });
    }

    bool complete_one() {
        if (!_queue.empty()) {
            auto r = std::move(_queue.front());
            _queue.pop_front();
            r.counter--;
            r.complete.set_value();
            return true;
        }

        return false;
    }

    future<> close() {
        BOOST_CHECK_EQUAL(_appends, _max_appends);
        return _file->close();
    }

    // Checks that a clone from the file runs together with reads and other such clones,
    // but not with writes or size-changing operations. Must run in a thread.
    static void test_clone_source_ordering(tmp_dir& t) {
        auto fd = file_desc::open((t.get_path() / "clone_source.tmp").native(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        // Make room for writes that don't change the file size.
        fd.truncate(16 * _block_size);
        auto f = seastar::testing::make_append_challenged_posix_file(fd, 1, false, {});

        struct tracked_op {
            bool started = false;
            promise<> complete;
            future<> done = make_ready_future<>();
        };
        auto start = [&] (tracked_op& op, opcode type) {
            op.done = f->enqueue(type, 0, _block_size, [&op] {
                op.started = true;
                return op.complete.get_future();
            });
        };
        auto finish = [] (tracked_op& op) {
            op.complete.set_value();
            op.done.get();
        };
        // An operation's completion is processed by the queue in a separate task.
        auto wait_started = [] (tracked_op& op) {
            for (int i = 0; i < 1000 && !op.started; ++i) {
                yield().get();
            }
            BOOST_REQUIRE(op.started);
        };

        tracked_op write1, clone1, clone2, read, write2, clone3, truncate;
        start(write1, opcode::write);
        BOOST_REQUIRE(write1.started);
        // The clones wait for the write.
        start(clone1, opcode::clone_source);
        start(clone2, opcode::clone_source);
        BOOST_REQUIRE(!clone1.started);
        finish(write1);
        wait_started(clone1);
        wait_started(clone2);
        // Reads don't wait for the clones, but writes do.
        start(read, opcode::read);
        BOOST_REQUIRE(read.started);
        start(write2, opcode::write);
        BOOST_REQUIRE(!write2.started);
        finish(clone1);
        yield().get();
        BOOST_REQUIRE(!write2.started);
        finish(clone2);
        // The read is still running, and doesn't hold up the write.
        wait_started(write2);
        finish(write2);
        finish(read);
        // Size-changing operations wait for a clone.
        start(clone3, opcode::clone_source);
        wait_started(clone3);
        start(truncate, opcode::truncate);
        yield().get();
        BOOST_REQUIRE(!truncate.started);
        finish(clone3);
        wait_started(truncate);
        finish(truncate);
        f->close().get();
    }
};
}

static void test_append_challenged_posix_file_concurrency(tmp_dir& t, unsigned c) {
    seastar::testing::append_challenged_posix_file_test test(t, c, false);

    std::deque<future<>> futs;
    for (unsigned i = 0; i < 64; i++) {
        futs.push_back(test.write_one());
    }

    while (!futs.empty()) {
        while (!test.complete_one()) {
            yield().get();
        }
        futs.front().get();
        futs.pop_front();
    }
    test.close().get();
}

static void test_append_challenged_posix_file_flush(tmp_dir& t) {
    seastar::testing::append_challenged_posix_file_test test(t, 1, true);

    std::deque<future<>> futs;
    for (unsigned i = 0; i < 4; i++) {
        futs.push_back(test.write_one());
    }
    futs.push_back(test.flush());
    for (unsigned i = 0; i < 4; i++) {
        futs.push_back(test.write_one());
    }

    while (!futs.empty()) {
        while (!test.complete_one()) {
            yield().get();
        }
        futs.front().get();
        futs.pop_front();
    }
    test.close().get();
}

SEASTAR_TEST_CASE(test_append_challenged_posix_file_impl) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        test_append_challenged_posix_file_concurrency(t, 0);
        test_append_challenged_posix_file_concurrency(t, 1);
        test_append_challenged_posix_file_flush(t);
        seastar::testing::append_challenged_posix_file_test::test_clone_source_ordering(t);
    });
}

// Checks that clone_range() can be given the last reference to its source, even
// if it completes immediately. Run with TMPDIR on an append-challenged filesystem
// (e.g. XFS), in a mode other than debug, to exercise immediate completion.
SEASTAR_TEST_CASE(test_clone_range_last_source_reference) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        auto make_file = [&] (std::string_view name) {
            return open_file_dma((t.get_path() / name).native(), open_flags::rw | open_flags::create | open_flags::truncate).get();
        };
        auto dst = make_file("dst");
        auto close_dst = deferred_close(dst);
        // An empty clone, and one that fails the range check; neither reaches the kernel.
        dst.clone_range(make_file("src1"), 0, 0, 0).get();
        BOOST_REQUIRE_EXCEPTION(dst.clone_range(make_file("src2"), 0, 4096, 0).get(), std::system_error,
                [] (const std::system_error& e) { return e.code().value() == EINVAL; });
    });
}

// Helper class for test_posix_file_impl.
// Copies data from external buffer in it read() operation, but
// doesn't provide more than a single block at one, to force the
// do_dma_read_bulk() issue several reads
class test_posix_file_impl : public posix_file_impl {
    const temporary_buffer<char>& _data;
public:
    static constexpr size_t block_size = 512;
    virtual future<size_t> write_dma(uint64_t pos, const void* buffer, size_t len, io_intent* i) noexcept override { abort(); }
    virtual future<size_t> write_dma(uint64_t pos, std::vector<iovec> iov, io_intent* i) noexcept override { abort(); }
    virtual future<size_t> read_dma(uint64_t pos, std::vector<iovec> iov, io_intent* i) noexcept override { abort(); }
    virtual std::unique_ptr<seastar::file_handle_impl> dup() override { abort(); }

    virtual future<size_t> read_dma(uint64_t pos, void* buffer, size_t len, io_intent* i) noexcept override {
        fmt::print("  IO {}:{}\n", pos, len);

        if (pos >= _data.size()) {
            return make_ready_future<size_t>(0);
        }

        BOOST_REQUIRE(!(pos & (block_size - 1)));
        BOOST_REQUIRE(!(len & (block_size - 1)));
        BOOST_REQUIRE(!((uintptr_t)(buffer) & (block_size - 1)));

        size_t avail = std::min(_data.size() - pos, size_t(block_size));
        size_t rlen = std::min(len, avail);
        std::memcpy(buffer, _data.get() + pos, rlen);
        return make_ready_future<size_t>(rlen);
    }

    test_posix_file_impl(const temporary_buffer<char>& d)
        : posix_file_impl(0, {}, nullptr, 0, block_size, block_size, block_size, block_size, nowait_mode::yes, true, true)
        , _data(d)
    {}
};

// Test that posix file bulk reading code works
// Prepares a lengthy buffer and a file reading from it, then
// runs a test with various (aligned and (!) not) offsets and
// lengths, checking that the returned buffer for sanity and
// to contain the bytes that it claims to contain
SEASTAR_THREAD_TEST_CASE(test_posix_file_dma_read_bulk) {
    static constexpr size_t data_size = 5 * test_posix_file_impl::block_size + 123;
    temporary_buffer<char> data(data_size);
    auto random_engine = testing::local_random_engine;
    auto dist = std::uniform_int_distribution<int>(0, 255);
    std::ranges::generate(data.get_write(), data.end(), [&] { return static_cast<char>(dist(random_engine)); });
    auto f = std::make_unique<test_posix_file_impl>(data);

    auto read_and_validate = [&] (size_t offset, size_t length) {
        fmt::print("Check {}:{}\n", offset, length);
        auto buf = f->dma_read_bulk(offset, length, nullptr).get();
        fmt::print(" read returned {} bytes\n", buf.size());
        if (offset >= data.size()) {
            // read past EOF --> empty buffer
            BOOST_REQUIRE_EQUAL(buf.size(), 0);
        } else {
            size_t avail = std::min(data.size() - offset, length);
            // must have read at least what's available
            BOOST_REQUIRE_GE(buf.size(), avail);
            // no read past EOF
            BOOST_REQUIRE_LE(offset + buf.size(), data.size());
            BOOST_REQUIRE(std::memcmp(buf.get(), data.get() + offset, buf.size()) == 0);
        }
    };

    for (size_t offset : {size_t(0), test_posix_file_impl::block_size, 3 * test_posix_file_impl::block_size, data_size - test_posix_file_impl::block_size, data_size}) {
        for (size_t len : { test_posix_file_impl::block_size, test_posix_file_impl::block_size * 3 }) {
            for (ssize_t mis_off : { 0, -41, 87 }) {
                for (ssize_t mis_len : { 0, -63, 25 }) {
                    if (ssize_t(offset) + mis_off < 0) {
                        continue;
                    }

                    read_and_validate(offset + mis_off, len + mis_len);
                }
            }
        }
    }
}

SEASTAR_TEST_CASE(test_rename) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        sstring filename1 = (t.get_path() / "testfile1.tmp").native();
        sstring filename2 = (t.get_path() / "testfile2.tmp").native();
        sstring filename3 = (t.get_path() / "testfile3.tmp").native();
        auto f = open_file_dma(filename1, default_create_open_flags).get();
        f.close().get();
        f = open_file_dma(filename3, default_create_open_flags).get();
        f.close().get();
        rename_file(filename1, filename2).get();
        BOOST_REQUIRE(file_exists(filename2).get());
        BOOST_REQUIRE(!file_exists(filename1).get());
        BOOST_REQUIRE_THROW(rename_file(filename3, filename2, rename_flags::noreplace).get(), std::system_error);
        BOOST_REQUIRE(file_exists(filename3).get());
        rename_file(filename3, filename1, rename_flags::noreplace).get();
        BOOST_REQUIRE(file_exists(filename1).get());
        BOOST_REQUIRE(file_exists(filename2).get());
        BOOST_REQUIRE(!file_exists(filename3).get());
    });
}

SEASTAR_TEST_CASE(test_query_statx_mem_align) {
    return tmp_dir::do_with_thread([] (tmp_dir& t) {
        if (!internal::kernel_uname().whitelisted({"6.1"})) {
            // the running kernel predates STATX_DIOALIGN
            return;
        }
        sstring filename = (t.get_path() / "testfile.tmp").native();
        int fd = ::open(filename.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        BOOST_REQUIRE_GE(fd, 0);
        auto close_fd = defer([fd] () noexcept { ::close(fd); });
        struct statfs sfs;
        BOOST_REQUIRE_EQUAL(::fstatfs(fd, &sfs), 0);
        auto fstype = static_cast<unsigned long>(sfs.f_type);
        if (fstype != internal::fs_magic::xfs && fstype != internal::fs_magic::ext4) {
            // STATX_DIOALIGN reporting also depends on the filesystem; only
            // assert on filesystems that have supported it since 6.1
            return;
        }
        auto align = internal::query_statx_mem_align(fd);
        BOOST_REQUIRE(align.has_value());
        BOOST_REQUIRE_GT(*align, 0u);
    });
}
