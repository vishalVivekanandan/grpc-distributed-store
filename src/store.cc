#include "threadpool.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <grpc++/grpc++.h>

#include "store.grpc.pb.h"
#include "vendor.grpc.pb.h"

struct VendorState {
  std::vector<std::string> backends;
  size_t next_index = 0;
};

struct AppConfig {
  std::string vendor_file;
  std::string listen_address;
  size_t max_threads = 0;
};

struct VendorCall {
  std::unique_ptr<vendor::Vendor::Stub> stub;
  grpc::ClientContext context;
  vendor::BidQuery request;
  vendor::BidReply reply;
  grpc::Status status;
  std::unique_ptr<grpc::ClientAsyncResponseReader<vendor::BidReply>> rpc;
};

class VendorDirectory {
 public:
  
 // load vendor names and backend addresses from config file
  bool Load(const std::string& path) {
    std::ifstream input(path);
    if (!input.is_open()) {
      std::cerr << "Failed to open vendor file: " << path << std::endl;
      return false;
    }
    Reset();
    return ReadLines(input);
  }

  // return vendor names in the same order as file
  std::vector<std::string> VendorNames() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return order_;
  }

  // returns next backend for one vendor using round robin
  std::string NextBackend(const std::string& vendor) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& state = FindState(vendor);
    std::string address = state.backends[state.next_index];
    state.next_index = (state.next_index + 1) % state.backends.size();
    return address;
  }

 private:
  // clears all loaded vendors and backend cursors
  void Reset() {
    current_vendor_.clear();
    states_.clear();
    order_.clear();
  }

  // parses every line from vendor config stream
  bool ReadLines(std::istream& input) {
    std::string line;
    while (std::getline(input, line)) {
      if (!ParseLine(line)) {
        std::cerr << "Invalid vendor file line: " << line << std::endl;
        return false;
      }
    }
    return !states_.empty() && AllVendorsHaveBackends();
  }

  // parses one vendor line or backend line from the file
  bool ParseLine(const std::string& raw_line) {
    std::string line = TrimCopy(raw_line);
    if (IsBlankLine(line)) {
      return true;
    }
    return IsBackendLine(line) ? HandleBackendLine(line) : HandleVendorLine(line);
  }

  // returns true when line has no visible characters
  bool IsBlankLine(const std::string& line) const {
    return line.empty();
  }

  // returns true when line describes a backend address
  bool IsBackendLine(const std::string& line) const {
    return !line.empty() && line.front() == '-';
  }

  // adds new vendor and makes it the current parse target
  bool HandleVendorLine(const std::string& line) {
    AddVendor(line);
    current_vendor_ = line;
    return true;
  }

  // adds one backend address under current vendor
  bool HandleBackendLine(const std::string& line) {
    if (current_vendor_.empty()) {
      return false;
    }
    AddBackend(current_vendor_, BackendAddress(line));
    return true;
  }

  // registers a vendor if it has not been seen before
  void AddVendor(const std::string& name) {
    if (states_.count(name)) {
      return;
    }
    states_[name] = VendorState();
    order_.push_back(name);
  }

  // appends one backend address to a vendor entry
  void AddBackend(const std::string& vendor, const std::string& address) {
    FindState(vendor).backends.push_back(address);
  }

  // returns true when every loaded vendor has at least one backend
  bool AllVendorsHaveBackends() const {
    for (const auto& name : order_) {
      if (FindStateConst(name).backends.empty()) {
        return false;
      }
    }
    return true;
  }

  // returns mutable vendor state entry by name
  VendorState& FindState(const std::string& vendor) {
    return states_.at(vendor);
  }

  // returns const vendor state entry by name
  const VendorState& FindStateConst(const std::string& vendor) const {
    return states_.at(vendor);
  }

  // removes leading and trailing whitespace from lines
  std::string TrimCopy(const std::string& text) const {
    size_t start = text.find_first_not_of(" \t\r\n");
    size_t end = text.find_last_not_of(" \t\r\n");
    if (start == std::string::npos) {
      return "";
    }
    return text.substr(start, end - start + 1);
  }

  // extracts the backend address from a backend line
  std::string BackendAddress(const std::string& line) const {
    return TrimCopy(line.substr(1));
  }

  mutable std::mutex mutex_;
  std::unordered_map<std::string, VendorState> states_;
  std::vector<std::string> order_;
  std::string current_vendor_;
};

class AsyncStoreServer;

class CallData {
 public:
  // creates one async request state machine for the store service
  CallData(store::Store::AsyncService* service, grpc::ServerCompletionQueue* cq,
           AsyncStoreServer* server)
      : service_(service), cq_(cq), server_(server), responder_(&context_),
        state_(CREATE) {
    Proceed(true);
  }

  // advances the async state machine for one client request
  void Proceed(bool ok) {
    if (!ok) {
      delete this;
      return;
    }
    if (state_ == CREATE) {
      RequestRpc();
      return;
    }
    if (state_ == PROCESS) {
      SpawnNext();
      DispatchWork();
      return;
    }
    delete this;
  }

  // returns product name for the current client request
  std::string ProductName() const {
    return request_.product_name();
  }

  // appends one bid into the outgoing reply message
  void AddBid(double price, const std::string& vendor_id) {
    auto* product = reply_.add_products();
    product->set_price(price);
    product->set_vendor_id(vendor_id);
  }

  // finishes the current client RPC with the collected reply
  void Finish() {
    state_ = FINISH;
    responder_.Finish(reply_, grpc::Status::OK, this);
  }

 private:
  // requests one new incoming store RPC from gRPC
  void RequestRpc() {
    state_ = PROCESS;
    service_->RequestgetProducts(&context_, &request_, &responder_, cq_, cq_,
                                 this);
  }

  // allocates next handler so the server stays receptive
  void SpawnNext() {
    new CallData(service_, cq_, server_);
  }

  // hands the current request to the store worker pool
  void DispatchWork();

  enum State { CREATE, PROCESS, FINISH };

  store::Store::AsyncService* service_;
  grpc::ServerCompletionQueue* cq_;
  AsyncStoreServer* server_;
  grpc::ServerContext context_;
  store::ProductQuery request_;
  store::ProductReply reply_;
  grpc::ServerAsyncResponseWriter<store::ProductReply> responder_;
  State state_;
};

class AsyncStoreServer {
 public:
  // stores config and starts a worker pool for request processing
  explicit AsyncStoreServer(const AppConfig& config)
      : config_(config), pool_(config.max_threads) {}

  // starts the async store server and polls the completion queue
  int Run() {
    if (!vendors_.Load(config_.vendor_file)) {
      return EXIT_FAILURE;
    }
    if (!BuildServer()) {
      return EXIT_FAILURE;
    }
    PrimeServer();
    PollEvents();
    return EXIT_SUCCESS;
  }

  // submits one accepted request to the worker pool for processing
  void Submit(CallData* call) {
    pool_.Submit([this, call]() { ProcessRequest(call); });
  }

 private:
  // builds async gRPC server and its completion queue
  bool BuildServer() {
    grpc::ServerBuilder builder;
    builder.AddListeningPort(config_.listen_address,
                             grpc::InsecureServerCredentials());
    builder.RegisterService(&service_);
    cq_ = builder.AddCompletionQueue();
    server_ = builder.BuildAndStart();
    return server_ != nullptr;
  }

  // creates first request handler and prints the listen address
  void PrimeServer() {
    new CallData(&service_, cq_.get(), this);
    std::cout << "Store listening on " << config_.listen_address << std::endl;
  }

  // polls async completion events until the server shuts down
  void PollEvents() {
    void* tag = nullptr;
    bool ok = false;
    while (cq_->Next(&tag, &ok)) {
      static_cast<CallData*>(tag)->Proceed(ok);
    }
  }

  // processes one accepted request on a worker thread
  void ProcessRequest(CallData* call) {
    grpc::CompletionQueue cq;
    auto calls = LaunchVendorCalls(call->ProductName(), &cq);
    CollectVendorReplies(call, &cq, calls);
    cq.Shutdown();
    call->Finish();
  }

  // launches one async vendor RPC per vendor for the current product
  std::vector<std::unique_ptr<VendorCall>> LaunchVendorCalls(
      const std::string& product, grpc::CompletionQueue* cq) {
    std::vector<std::unique_ptr<VendorCall>> calls;
    for (const auto& vendor : vendors_.VendorNames()) {
      calls.push_back(MakeVendorCall(vendor, product));
      StartVendorCall(calls.back().get(), cq);
    }
    return calls;
  }

  // creates one async vendor RPC state object for a selected backend
  std::unique_ptr<VendorCall> MakeVendorCall(const std::string& vendor,
                                             const std::string& product) {
    auto call = std::make_unique<VendorCall>();
    call->request.set_product_name(product);
    call->stub = MakeStub(vendors_.NextBackend(vendor));
    return call;
  }

  // starts one async unary RPC to a vendor backend
  void StartVendorCall(VendorCall* call, grpc::CompletionQueue* cq) {
    call->rpc = call->stub->PrepareAsyncgetProductBid(&call->context,
                                                      call->request, cq);
    call->rpc->StartCall();
    call->rpc->Finish(&call->reply, &call->status, call);
  }

  // collects all vendor completions and appends successful bids
  void CollectVendorReplies(CallData* call, grpc::CompletionQueue* cq,
                            std::vector<std::unique_ptr<VendorCall>>& calls) {
    for (size_t i = 0; i < calls.size(); ++i) {
      void* tag = nullptr;
      bool ok = false;
      if (!cq->Next(&tag, &ok)) {
        break;
      }
      HandleVendorReply(call, static_cast<VendorCall*>(tag), ok);
    }
  }

  // appends completed vendor bid if the RPC succeeded
  void HandleVendorReply(CallData* call, VendorCall* vendor_call, bool ok) {
    if (!ok || !vendor_call->status.ok()) {
      return;
    }
    call->AddBid(vendor_call->reply.price(), vendor_call->reply.vendor_id());
  }

  // creates a vendor stub for the given backend address
  std::unique_ptr<vendor::Vendor::Stub> MakeStub(const std::string& address) {
    auto channel = grpc::CreateChannel(address,
                                       grpc::InsecureChannelCredentials());
    return vendor::Vendor::NewStub(channel);
  }

  AppConfig config_;
  ThreadPool pool_;
  VendorDirectory vendors_;
  store::Store::AsyncService service_;
  std::unique_ptr<grpc::ServerCompletionQueue> cq_;
  std::unique_ptr<grpc::Server> server_;
};

// dispatches request to the owning async store server for processing on a worker thread
void CallData::DispatchWork() {
  server_->Submit(this);
}

// prints required command line format for the store binary
void PrintUsage() {
  std::cerr << "Usage: ./store <vendor_file> <listen_ip:port> <max_threads>"
            << std::endl;
}

// parses configured thread count from argv
size_t ParseThreadCount(const char* text) {
  return static_cast<size_t>(std::strtoul(text, nullptr, 10));
}

// parses required command line arguments into a config struct
bool ParseArgs(int argc, char** argv, AppConfig* config) {
  if (argc != 4) {
    return false;
  }
  config->vendor_file = argv[1];
  config->listen_address = argv[2];
  config->max_threads = ParseThreadCount(argv[3]);
  return config->max_threads > 0;
}

// starts the async store server using the supplied config
int RunServer(const AppConfig& config) {
  AsyncStoreServer server(config);
  return server.Run();
}

// atarts the store using the command line arguments from main
int main(int argc, char** argv) {
  AppConfig config;
  if (!ParseArgs(argc, argv, &config)) {
    PrintUsage();
    return EXIT_FAILURE;
  }
  return RunServer(config);
}
