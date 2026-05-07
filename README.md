Project 3 - Distributed Store using gRPC - Vishal Vivekanandan

This project implements the store service. For each product query, the store contacts exactly one backend per vendor, 
collects the returned bids, and sends the combined results back to the client.

The thread pool is a fixed-size pool of worker threads with a task queue, a mutex, a condition variable, and a stopping flag

Submit() pushes a task into the queue and wakes a worker. Each worker waits for work, runs one task, then returns to waiting. On shutdown, the pool wakes all workers and joins them.

The thread pool is used to process accepted client requests. After the async store server accepts a request, it submits the request work to the pool. 
A worker then performs the vendor RPC work and finishes the client response.

The store-server side uses asynchronous gRPC with Store::AsyncService, a server completion queue, and a CallData state machine per request.
A CallData object registers one getProducts RPC. When a request arrives, it spawns the next CallData so the server can keep accepting requests, then submits the current request to the thread pool. 
After processing, the reply is sent asynchronously.

The store-client side uses asynchronous gRPC. For each accepted client request, a worker thread creates a local vendor completion queue, selects one backend per vendor using round-robin, 
launches one async vendor RPC per vendor, waits for all vendor completions, appends successful bids to the reply, and finishes the client response.

The store keeps shared per-vendor backend state including an ordered backend list, and the next backend index.

Round-robin is per vendor, shared across the entire store process, not reset per request, and not reset per worker thread. The first request for a vendor uses the first listed backend. 
Access to the round-robin state is mutex-protected.

The vendor file contains a vendor name line and one or more backend lines prefixed by -. The parser preserves vendor order and checks that every vendor has at least one backend.
If a vendor backend is unavailable or its RPC fails, that bid is skipped and the store still returns all successful bids from the remaining vendors.

Observed behavior:
- concurrent client requests were accepted
- each query returned one bid per available vendor
- vendor backend addresses rotated over time, matching round-robin
- unavailable vendor backends produced partial results instead of total failure

References
- Project 3 README
- gRPC C++ helloworld example and async server/client completion queue examples
- C++ references for std::thread, std::mutex, std::condition_variable, and std::queue
