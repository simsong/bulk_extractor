#include "config.h"
#include "threadpool.h"
#include "scanner_set.h"

#include <memory>

thread_pool::thread_pool(scanner_set &ss_): ss(ss_)
{
}

void thread_pool::launch_workers(size_t num_workers)
{
    for (size_t i=0; i < num_workers; i++){
        auto w = std::make_unique<worker>(*this, i);
        auto thread = std::make_unique<std::thread>();
        std::lock_guard<std::mutex> lock(M);
        workers.insert(w.get());
        try {
            threads.insert(thread.get());
            *thread = std::thread(&worker::start_worker, static_cast<void *>(w.get()));
        }
        catch (...) {
            workers.erase(w.get());
            threads.erase(thread.get());
            throw;
        }
        w.release();
        thread.release();
    }
}


thread_pool::~thread_pool()
{
    /* We previously sent the termination message to all of the sub-threads here.
     * However, their terminating caused wacky problems with the malloc library.
     * So we just leave them floating around now. Doesn't matter much, because
     * the main process will die soon enough.
     */
    for (auto &it : threads ){
        if (it->joinable()) {
            it->join();
        }
        delete it;
    }
}

/*
 * Wait until there are no tasks and none of the threads are running
 */
void thread_pool::wait_for_tasks()
{
    std::unique_lock<std::mutex> lock(M);
    if(debug) std::cerr << "thread_pool::wait_for_tasks  work_queue.size()=" << work_queue.size() << std::endl;
    if(debug) std::cerr << "thread_pool::wait_for_tasks  got lock work_queue.size()=" << work_queue.size() << " working_workers=" << working_workers << std::endl;
    // wait until a thread is free (doesn't matter which)
    while (work_queue.size() > 0 || working_workers>0){
        if(debug) std::cerr << "thread_pool::wait_for_tasks work_queue.size()==" << work_queue.size() << "  working_workers=" << working_workers << std::endl;
        TO_WORKER.notify_one();         // wake up a worker in case one is sleeping
        TO_MAIN.wait( lock );           // wait for a message from a worker
    }
    if(debug) std::cerr << "thread_pool::wait_for_tasks  done. work_queue.size()=" << work_queue.size() <<  " working_workers=" << working_workers << std::endl;
};


void thread_pool::join()
{
    wait_for_tasks();    /* Wait until there are no messages in the work queue */
    std::unique_lock<std::mutex> lock(M);
    mode = 2;
    TO_WORKER.notify_all();
    TO_MAIN.wait(lock, [this] { return workers.empty(); });
    lock.unlock();
    for (auto *thread : threads) {
        if (thread->joinable()) {
            thread->join();
        }
    }
}

uint64_t thread_pool::producer_wait_ns() const
{
    std::lock_guard<std::mutex> lock(M);
    return main_wait_timer.elapsed_nanoseconds();
}

std::string thread_pool::producer_wait_text() const
{
    std::lock_guard<std::mutex> lock(M);
    return main_wait_timer.elapsed_text();
}

bool thread_pool::join(std::chrono::seconds maximum_wait)
{
    const auto deadline = std::chrono::steady_clock::now() + maximum_wait;
    std::unique_lock<std::mutex> lock(M);
    while (work_queue.size() > 0 || working_workers > 0) {
        TO_WORKER.notify_one();
        if (TO_MAIN.wait_until(lock, deadline) == std::cv_status::timeout) {
            return false;
        }
    }
    mode = 2;
    TO_WORKER.notify_all();
    if (!TO_MAIN.wait_until(lock, deadline, [this] { return workers.empty(); })) {
        return false;
    }
    lock.unlock();
    for (auto *thread : threads) {
        if (thread->joinable()) {
            thread->join();
        }
    }
    return true;
}

void thread_pool::main_thread_wait()
{
    std::unique_lock<std::mutex> lock(M);
    main_wait_timer.start();
    //TO_WORKER.notify_one();         // if a worker is sleeping, wake it up
    TO_MAIN.wait( lock );
    main_wait_timer.stop();
}


/*
 * This may be called from any thread.
 * Right now it only works if called by main thread.
 */

void thread_pool::push_task(const sbuf_t *sbuf, scanner_t *scanner)
{
    // The caller retained this reference for the worker. Failed submission owns its rollback.
    const auto cancel = [this](const sbuf_t *s) { ss.drop_sbuf_reference(s); };
    std::unique_ptr<const sbuf_t, decltype(cancel)> pending(sbuf, cancel);
    if (debug) {
        std::cerr << "thread_pool::push_task( ";
        if (sbuf) {
            std::cerr << *sbuf;
        } else {
            std::cerr << "nullptr";
        }
        std::cerr << " , scanner=" << scanner << ") ";
    }
    std::unique_lock<std::mutex> lock(M);
    /* In the main thread, make sure there is a free worker before continuing.
     * We don't do this in the worker threads because we want them to clear.
     */
    if (main_thread == std::this_thread::get_id() && scanner==nullptr) {
        while (freethreads==0){               // if there are no free threads, wait.
            main_wait_timer.start();
            //TO_WORKER.notify_one();         // if a worker is sleeping, wake it up
            TO_MAIN.wait( lock );
            main_wait_timer.stop();
        }
    }

    work_queue.emplace(sbuf, scanner);
    pending.release();                 // the worker now owns the reference
    TO_WORKER.notify_one();
};


void thread_pool::push_task(const sbuf_t *sbuf)
{
    push_task(sbuf, nullptr);
}


int thread_pool::get_free_count() const
{
    std::lock_guard<std::mutex> lock(M);
    return freethreads;
};

size_t thread_pool::get_worker_count() const
{
    std::lock_guard<std::mutex> lock(M);
    return workers.size();
}

size_t thread_pool::get_tasks_queued() const
{
    std::lock_guard<std::mutex> lock(M);
    return work_queue.size();
}


void thread_pool::debug_pool(std::ostream &os) const
{
    os << " worker_count: " << get_worker_count()
       << " free_count: "   << get_free_count()
       << " tasks_queued: " << get_tasks_queued()
       << std::endl;
}

/* Launch the worker. It's kept on the per-thread stack. When it is done, delete it.
 */
void * worker::start_worker(void *arg)
{
    worker *w = static_cast<class worker *>(arg);
    auto ret = w->run();
    delete w;
    return ret;
}


/* Run the worker.
 * Note that we used to throw internal errors, but this caused problems with some versions of GCC.
 * Now we simply return when there is an error.
 */
void *worker::run()
{
    if (tp.debug) std::cerr << "worker " << std::this_thread::get_id() << " starting " << std::endl;
    {
        std::lock_guard<std::mutex> lock(tp.M);
        tp.freethreads++;       // this thread is free
    }
    while(true){
	/* Get the lock, then wait for the queue to be empty.
	 * If it is not empty, wait for the lock again.
	 */
        thread_pool::work_unit wu;
        {
            std::unique_lock<std::mutex> lock( tp.M );
            if (tp.debug) std::cerr << "worker " << std::this_thread::get_id() << " has lock " << std::endl;
            worker_wait_timer.start();  // waiting for work
            while (tp.work_queue.empty() && tp.mode != 2) {
                if (tp.debug) std::cerr << "worker " << std::this_thread::get_id() << " waiting " << std::endl;
                /* I didn't get any work; go to sleep */
                //std::cerr << std::this_thread::get_id() << " #1 tp.tasks.size()=" << tp.tasks.size() << std::endl;
                tp.ss.thread_set_status("waiting");
                tp.TO_MAIN.notify_one(); // if main is sleeping, wake it up
                tp.TO_WORKER.wait_for(lock, std::chrono::seconds(1));
                //std::cerr << std::this_thread::get_id() << " #2 tp.tasks.size()=" << tp.tasks.size() << std::endl;
            }
            if (tp.mode == 2 && tp.work_queue.empty()) {
                tp.freethreads--;
                break;
            }
            worker_wait_timer.stop();   // no longer waiting
            tp.ss.thread_set_status("working");

            /* Worker still has the lock */
            wu = tp.work_queue.front();
            tp.work_queue.pop();           // remove it
            tp.freethreads--;           // no longer free
            tp.working_workers++;       // a worker is working
        }
        /* dispatch the work unit.
         * if wu.scanner is not set, process_sbuf will run all scanners in sequence, or schedule each.
         * if wu.scanner is set, process_sbuf will just run that one scanner.
         */
        if (wu.scanner) {
            tp.ss.process_sbuf( wu.sbuf, wu.scanner);
        }
        else {
            tp.ss.process_sbuf( wu.sbuf);
        }
        tp.ss.release_sbuf(wu.sbuf);
        tp.working_workers--;
        {
            std::unique_lock<std::mutex> lock( tp.M );
            tp.freethreads++;        // and now the thread is free again!
            tp.TO_MAIN.notify_one(); // tell the master that we are free!
        }
    }
    tp.ss.thread_set_status("exiting");
    if (tp.debug) std::cerr << std::this_thread::get_id() << " exiting "<< std::endl;
    tp.total_worker_wait_ns.fetch_add(worker_wait_timer.running_nanoseconds(), std::memory_order_relaxed);
    tp.ss.thread_set_status("exited");
    {
        std::lock_guard<std::mutex> lock(tp.M);
        tp.workers.erase(this);
    }
    tp.TO_MAIN.notify_all();
    return nullptr;
}
