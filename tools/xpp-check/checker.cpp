/*
 * xpp-check: rejects task submissions that cannot be shown safe to migrate
 * between worker threads. Anything the rules below do not recognise is an
 * error. See README.md for the rules and their limits.
 */

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <clang/AST/ASTConsumer.h>
#include <clang/AST/Attr.h>
#include <clang/AST/ExprCXX.h>
#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/AST/StmtCXX.h>
#include <clang/Driver/Types.h>
#include <clang/Frontend/CompilerInstance.h>
#include <clang/Frontend/FrontendAction.h>
#include <clang/Tooling/JSONCompilationDatabase.h>
#include <clang/Tooling/Tooling.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <xpp/hash_set.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/tree_map.h>
#include <xpp/tree_set.h>
#include <xpp/vec.h>

namespace {
using namespace clang;
namespace cl = llvm::cl;

// Use LLVM's string parser at the command-line boundary.
cl::OptionCategory    category("xpp-check options");
cl::opt<std::string>  buildPath("p", cl::desc("Directory containing compile_commands.json"),
                                cl::Required, cl::cat(category));
cl::list<std::string> entryNames("entry",
                                 cl::desc("Qualified name of a migratable entry (repeatable)"),
                                 cl::cat(category));
cl::opt<std::string>
                      outputFilter("output-filter",
                                   cl::desc("Only use compile commands whose output contains this text"),
                                   cl::cat(category));
cl::opt<bool>         allowNoEntries("allow-no-entries",
                                     cl::desc("Succeed even if no submission was found"),
                                     cl::cat(category));
cl::list<std::string> extraArgs("extra-arg", cl::desc("Extra compiler argument (repeatable)"),
                                cl::cat(category));
cl::opt<bool>         noToolchainArgs("no-toolchain-args",
                                      cl::desc("Do not add resource-dir, libc++ and sysroot arguments"),
                                      cl::cat(category));
cl::opt<std::string>
  xppInclude("xpp-include", cl::desc("Directory holding the real xpp/ headers that are trusted"),
#ifdef XPP_CHECK_XPP_INCLUDE
             cl::init(XPP_CHECK_XPP_INCLUDE),
#endif
             cl::cat(category));
cl::list<std::string> sources(cl::Positional, cl::desc("<sources>"), cl::OneOrMore,
                              cl::cat(category));

unsigned submissionCount = 0;
unsigned predicateCount  = 0;

llvm::StringRef view(llvm::StringRef text) {
  return text;
}

llvm::StringRef view(const xpp::String &text) {
  return {reinterpret_cast<const char *>(text.as_bytes().data()), text.len()};
}

llvm::StringRef view(const xpp::Vec<char> &bytes) {
  return {bytes.data(), bytes.len()};
}

void appendText(xpp::String &out, llvm::StringRef part) {
  XPP_IF_OK(text, xpp::Str::from_utf8(part.data(), part.size())) {
    return out.push_str(*text);
  }
  out.push_str(xpp::String::from_utf8_lossy(part.data(), part.size()));
}

template <class... Parts> xpp::String message(const Parts &...parts) {
  xpp::String out((view(parts).size() + ...));
  (appendText(out, view(parts)), ...);
  return out;
}

// Namespaces and classes without template arguments or inline namespaces, so
// that "std::__1::vector<int>" and "xpp::Promise<void>::then" match by name.
void appendScope(xpp::String &name, const DeclContext *dc, size_t suffixLength) {
  // Count on the way out, then fill one buffer from the outermost scope in.
  for (; dc && !dc->isTranslationUnit(); dc = dc->getParent()) {
    llvm::StringRef scope;
    if (const auto *ns = llvm::dyn_cast<NamespaceDecl>(dc)) {
      if (ns->isInline()) continue;
      scope = ns->getName();
    } else if (const auto *record = llvm::dyn_cast<RecordDecl>(dc)) {
      scope = record->getName();
    } else {
      continue;
    }
    appendScope(name, dc->getParent(), suffixLength + scope.size() + 2);
    appendText(name, scope);
    name.push_str("::");
    return;
  }
  name.reserve(suffixLength);
}

xpp::String plainName(const NamedDecl *decl) {
  xpp::String name;
  auto        qualify = [&](llvm::StringRef leaf) {
    appendScope(name, decl->getDeclContext(), leaf.size());
    appendText(name, leaf);
  };
  if (decl->getDeclName().isIdentifier())
    qualify(decl->getName());
  else
    qualify(decl->getNameAsString());
  return name;
}

// LLVM filesystem and compiler arguments are byte sequences, even when they
// cannot be decoded as UTF-8. Compare borrowed views without copying on lookup.
struct ByteLess {
  template <class A, class B> bool operator()(const A &a, const B &b) const {
    return view(a) < view(b);
  }
};

xpp::Vec<char> copyBytes(llvm::StringRef value) {
  xpp::Vec<char> bytes(value.size());
  bytes.extend_from_slice({value.data(), value.size()});
  return bytes;
}

// Names select what to check. Trusting a declaration also requires that it was
// declared by the real header, so that a look-alike is verified or rejected.
llvm::StringRef realPath(llvm::StringRef path) {
  static xpp::TreeMap<xpp::Vec<char>, xpp::Vec<char>, ByteLess> cache;
  XPP_IF_SOME(found, cache.get(path)) {
    return view(*found);
  }
  llvm::SmallString<256> real;
  if (llvm::sys::fs::real_path(path, real)) real.clear();
  return view(cache.entry(copyBytes(path)).or_insert(copyBytes(real)));
}

llvm::StringRef xppDirectory() {
  static const auto directory = [] {
    llvm::SmallString<256> path(xppInclude);
    llvm::sys::path::append(path, "xpp");
    return realPath(path);
  }();
  return directory;
}

bool declaredUnder(const Decl *decl, llvm::StringRef root) {
  const auto &manager = decl->getASTContext().getSourceManager();
  const auto  loc     = manager.getExpansionLoc(decl->getLocation());
  if (loc.isInvalid()) return false;
  const auto file = manager.getFileEntryRefForID(manager.getFileID(loc));
  if (!file) return false;
  auto path = realPath(file->getName());
  return !root.empty() && path.consume_front(root) && path.starts_with("/");
}

bool fromXpp(const Decl *decl) {
  return declaredUnder(decl, xppDirectory());
}

bool fromToolchain(const Decl *decl) {
  if (!decl->getASTContext().getSourceManager().isInSystemHeader(decl->getLocation())) return false;
  for (const char *root :
       {XPP_CHECK_RESOURCE_DIR, XPP_CHECK_TOOLCHAIN_INCLUDE,
#ifdef __APPLE__
        XPP_CHECK_SYSROOT, "/Applications/Xcode.app", "/Library/Developer/CommandLineTools",
#endif
        "/usr/include", "/usr/lib"})
    if (declaredUnder(decl, realPath(root))) return true;
  return false;
}

bool genuine(const NamedDecl *decl) {
  if (const auto *record = llvm::dyn_cast<CXXRecordDecl>(decl))
    if (const auto *definition = record->getDefinition()) decl = definition;
  if (const auto *function = llvm::dyn_cast<FunctionDecl>(decl))
    if (const auto *definition = function->getDefinition()) decl = definition;
  const auto name = plainName(decl);
  if (name.starts_with("xpp::")) return fromXpp(decl);
  if (name.starts_with("std::")) return fromToolchain(decl);
  return false;
}

bool libraryType(QualType type, const char *name) {
  const auto *record = type.isNull() ? nullptr : type->getAsCXXRecordDecl();
  return record && plainName(record) == name && genuine(record);
}

QualType typeArgument(const CXXRecordDecl *record, unsigned index) {
  const auto *spec = llvm::dyn_cast<ClassTemplateSpecializationDecl>(record);
  if (!spec || index >= spec->getTemplateArgs().size()) return {};
  const auto &arg = spec->getTemplateArgs()[index];
  return arg.getKind() == TemplateArgument::Type ? arg.getAsType() : QualType();
}

// Older copies of the same headers wrapped a loop-bound AsyncFd. Only
// OwnedSocket delegates final deregistration to the registration's loop.
bool ownedSocket(const CXXRecordDecl *record) {
  const auto name = plainName(record);
  if ((name != "xpp::net::TcpStream" && name != "xpp::net::UdpSocket") || !genuine(record))
    return false;
  record = record->getDefinition();
  return record && !record->getNumBases() && !record->field_empty() &&
         std::next(record->field_begin()) == record->field_end() &&
         libraryType((*record->field_begin())->getType(), "xpp::net::_::OwnedSocket");
}

// Owned text and path values transfer their storage by value. Their borrowed
// views (Str, CStr, OsStr and Path) are intentionally not included.
bool ownedText(const CXXRecordDecl *record) {
  if (!genuine(record)) return false;
  const auto name = plainName(record);
  return name == "xpp::String" || name == "xpp::CString" || name == "xpp::OsString" ||
         name == "xpp::PathBuf";
}

// Code whose body and layout are never verified, only listed operations.
bool isLibrary(const Decl *decl) {
  if (decl->getASTContext().getSourceManager().isInSystemHeader(decl->getLocation())) return true;
  for (const DeclContext *dc = decl->getDeclContext(); dc; dc = dc->getParent())
    if (const auto *ns = llvm::dyn_cast<NamespaceDecl>(dc))
      if (ns->getParent()->isTranslationUnit() &&
          (ns->getName() == "std" || ns->getName() == "xpp"))
        return true;
  return false;
}

enum class Entry {
  None,
  Submission,
  Placed,
  Predicate,
  HttpDispatch
};

bool runtimeEntry(const xpp::String &name) {
  return name == "xpp::Runtime::spawn" || name == "xpp::Runtime::spawn_blocking" ||
         name == "xpp::Runtime::block_on" || name == "xpp::test::Node::spawn" ||
         name == "xpp::test::Node::spawn_shared" || name == "xpp::Executor::spawn" ||
         name == "xpp::task::spawn" || name == "xpp::task::spawn_blocking" ||
         name == "xpp::task::Scope::spawn" || name == "xpp::task::Scope::spawn_blocking" ||
         name == "xpp::task::Scope::spawn_service" || name == "xpp::task::JoinSet::spawn";
}

bool localEntry(const xpp::String &name) {
  return name == "xpp::task::spawn_local" || name == "xpp::task::Scope::spawn_local" ||
         name == "xpp::task::Scope::spawn_local_service" ||
         name == "xpp::task::JoinSet::spawn_local";
}

Entry entryKind(const FunctionDecl *function) {
  if (!function) return Entry::None;
  const auto name = plainName(function);
  if (runtimeEntry(name)) return Entry::Submission;
  // The executor comes before the task.
  if (name == "xpp::task::JoinSet::spawn_on") return Entry::Placed;
  if (name == "xpp::sync::Mutex::condvar") return Entry::Predicate;
  if (name == "xpp::http::dispatch") return Entry::HttpDispatch;
  for (const auto *decl : function->redecls())
    for (const auto *attr : decl->specific_attrs<AnnotateAttr>())
      if (attr->getAnnotation() == "xpp::migratable_entry") return Entry::Submission;
  for (const auto &entry : entryNames)
    if (view(name) == entry) return Entry::Submission;
  return Entry::None;
}

// Calls to entries inside these library functions pass on what their own
// caller submitted, or stay on the current loop. Any other caller is checked.
bool isForwarder(const FunctionDecl *function) {
  for (const DeclContext *dc = function; dc; dc = dc->getParent()) {
    const auto *outer = llvm::dyn_cast<FunctionDecl>(dc);
    if (!outer || !fromXpp(outer)) continue;
    const auto name = plainName(outer);
    if (runtimeEntry(name) || localEntry(name) || name == "xpp::task::JoinSet::spawn_on")
      return true;
    // Internal HTTP dispatch helpers pass on the caller's checked handler.
    if (name.starts_with("xpp::_::") || name.starts_with("xpp::task::_::") ||
        name == "xpp::http::_::DispatchHandler::operator()")
      return true;
  }
  return false;
}

// Initializes the array elements that a braced list leaves out.
const Expr *arrayFiller(const Stmt *stmt) {
  const auto *list = llvm::dyn_cast<InitListExpr>(stmt);
  return list ? list->getArrayFiller() : nullptr;
}

// Empty unless declaring this variable runs code the walk would not see.
const char *hiddenCode(const VarDecl *var) {
  if (var->hasAttr<CleanupAttr>()) return "cannot verify a cleanup function";
  if (var->getType()->isVariablyModifiedType()) return "cannot verify a variable length array";
  return nullptr;
}

const Expr *namedEntry(const Expr *expr, const FunctionDecl *&target) {
  if (const auto *unary = llvm::dyn_cast<UnaryOperator>(expr))
    if (unary->getOpcode() == UO_AddrOf) expr = unary->getSubExpr()->IgnoreUnlessSpelledInSource();
  if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(expr))
    target = llvm::dyn_cast<FunctionDecl>(ref->getDecl());
  return expr;
}

bool containsAwait(const Stmt *stmt) {
  if (!stmt) return false;
  if (llvm::isa<CoawaitExpr>(stmt) || llvm::isa<CoyieldExpr>(stmt)) return true;
  if (const auto *lambda = llvm::dyn_cast<LambdaExpr>(stmt))
    return llvm::any_of(lambda->capture_inits(), containsAwait);
  for (const auto *child : stmt->children())
    if (containsAwait(child)) return true;
  return false;
}

class Reporter {
protected:
  // Keep AST references until a diagnostic actually needs the qualified names.
  struct Frame {
    SourceLocation   location;
    const char      *description;
    const NamedDecl *target = nullptr;
  };
  ASTContext     &ctx;
  SourceLocation  site;
  const char     *siteNote;
  xpp::Vec<Frame> stack;

  Reporter(ASTContext &context, SourceLocation site, const char *siteNote)
      : ctx(context), site(site), siteNote(siteNote) {}

  void report(SourceLocation loc, DiagnosticsEngine::Level level, llvm::StringRef message) {
    auto &diag = ctx.getDiagnostics();
    auto  id =
      diag.getDiagnosticIDs()->getCustomDiagID(static_cast<DiagnosticIDs::Level>(level), "%0");
    diag.Report(loc.isValid() ? loc : site, id) << message;
  }

  void error(SourceLocation loc, llvm::StringRef text) {
    report(loc, DiagnosticsEngine::Error, text);
    for (size_t i = stack.len(); i; --i) {
      const auto &frame = stack[i - 1];
      const auto  note  = frame.target ? message("reached through ", frame.description, " '",
                                                 plainName(frame.target), "' here")
                                       : message("reached through ", frame.description, " here");
      report(frame.location, DiagnosticsEngine::Note, view(note));
    }
    report(site, DiagnosticsEngine::Note, siteNote);
  }

  template <class... Parts>
  void error(SourceLocation loc, llvm::StringRef first, const Parts &...rest) {
    error(loc, view(message(first, rest...)));
  }
};

// Checks everything reachable from one submission.
class Submission : Reporter {
public:
  Submission(ASTContext &context, SourceLocation site, bool httpBoundary = false)
      : Reporter(context, site, "submitted for migration here"), httpBoundary(httpBoundary) {}

  // HTTP dispatch takes a handler first and an optional Dispatch mode. The
  // handler is checked like a submitted task, with one owned Request by value.
  void httpDispatch(llvm::ArrayRef<const Expr *> args) {
    if (args.empty()) return error(site, "cannot verify an HTTP dispatch without a handler");
    if (args.size() > 2) return error(site, "cannot verify extra arguments to HTTP dispatch");
    if (args.size() == 2) {
      argument(args[1]);
      const auto *tag = args[1]->IgnoreImplicit()->getType()->getAsTagDecl();
      if (!tag || plainName(tag) != "xpp::http::Dispatch" || !genuine(tag))
        error(args[1]->getExprLoc(), "HTTP dispatch mode must be xpp::http::Dispatch");
    }
    const Expr *entry = args.front();
    // DispatchOperation owns its closure until after the child promise.
    const FunctionDecl *target = callable(entry, true);
    if (!target) {
      error(entry->getExprLoc(), "cannot verify the HTTP dispatch handler");
      return;
    }
    if (target->isVariadic() || target->getNumParams() != 1)
      return error(entry->getExprLoc(), "HTTP dispatch handler must accept one xpp::http::Request");
    const auto *param = target->getParamDecl(0);
    const auto  type  = param->getType();
    if (type->isReferenceType())
      error(param->getLocation(), "HTTP dispatch handler parameter is a borrowed reference");
    else if (!libraryType(type.getCanonicalType().getUnqualifiedType(), "xpp::http::Request"))
      error(param->getLocation(),
            "HTTP dispatch handler requires one owned xpp::http::Request by value");
  }

  void task(llvm::ArrayRef<const Expr *> args, bool retainsClosure) {
    if (args.empty()) return error(site, "cannot verify a submission without a task");
    const auto arguments = args.drop_front();
    for (const auto *arg : arguments)
      argument(arg);
    const Expr         *entry  = args.front();
    const FunctionDecl *target = callable(entry, retainsClosure);
    if (!target) {
      error(entry->getExprLoc(), "cannot verify the task body at this submission");
      return;
    }
    // Default arguments and conversions would run on the worker.
    if (target->isVariadic() || target->getNumParams() != arguments.size()) {
      error(entry->getExprLoc(), "task parameters do not match the submitted arguments");
      return;
    }
    for (unsigned i = 0; i < arguments.size(); ++i) {
      const auto *param = target->getParamDecl(i);
      if (param->getType()->isReferenceType())
        error(param->getLocation(), "task parameter is a borrowed reference");
      else if (!sameValue(arguments[i]->IgnoreImplicit()->getType(), param->getType()))
        error(arguments[i]->getExprLoc(), "task argument needs an unverified conversion to '",
              param->getType().getAsString(), "'");
    }
  }

private:
  void argument(const Expr *expr) {
    const auto type = expr->IgnoreImplicit()->getType();
    if (type->isArrayType()) {
      error(expr->getExprLoc(), "task argument is an array that may decay to a pointer");
      return;
    }
    transferred(type, expr->getExprLoc(), "task argument");
  }

  // Only HTTP dispatch entries rely on these owned HTTP boundary values.
  // General task submissions stay conservative and reject their internals.
  bool                            httpBoundary;
  xpp::HashSet<const FunctionDecl *>  seen;
  xpp::HashSet<const CXXRecordDecl *> membersSeen;
  xpp::HashSet<const LambdaExpr *>    capturesSeen;
  const FunctionDecl             *current     = nullptr;
  const Expr                     *directAwait = nullptr;
  // Locals in scope at the current point whose type may not cross a suspension.
  xpp::Vec<xpp::Pair<const VarDecl *, xpp::String>> live;

  static bool sameValue(QualType from, QualType to) {
    from = from.getNonReferenceType().getCanonicalType().getUnqualifiedType();
    to   = to.getNonReferenceType().getCanonicalType().getUnqualifiedType();
    return from == to || ((from->isArithmeticType() || from->isUnscopedEnumerationType()) &&
                          to->isArithmeticType());
  }

  // ---------------------------------------------------------------- types

  static const char *boundReason(const xpp::String &name) {
    if (name == "xpp::Rc" || name == "xpp::Weak" || name == "xpp::io::AsyncFd")
      return "thread-bound ";
    if (name == "xpp::Arc") return "shared writable handle ";
    if (name == "xpp::sys::MutexGuard" || name == "std::lock_guard" || name == "std::unique_lock" ||
        name == "std::scoped_lock" || name == "std::shared_lock")
      return "thread lock guard ";
    return nullptr;
  }

  bool ioResult(const CXXRecordDecl *record) const {
    if (plainName(record) != "xpp::Result" || !genuine(record) ||
        !libraryType(typeArgument(record, 1), "xpp::io::Error"))
      return false;
    const auto value = typeArgument(record, 0);
    return !value.isNull() && (value->isVoidType() || ctx.hasSameType(value, ctx.getSizeType()));
  }

  // HTTP boundary values are trusted only inside HTTP dispatch entries.
  bool httpValue(const CXXRecordDecl *record) const {
    if (!httpBoundary || !genuine(record)) return false;
    const auto name = plainName(record);
    return name == "xpp::http::Request" || name == "xpp::http::Response" ||
           (name == "xpp::Result" && libraryType(typeArgument(record, 0), "xpp::http::Response") &&
            libraryType(typeArgument(record, 1), "xpp::http::Error"));
  }

  // Empty when a value of this type may be moved to another thread. With
  // boundOnly, only reports types known to be tied to a thread.
  xpp::String why(QualType type, bool boundOnly = false) {
    xpp::HashSet<const CXXRecordDecl *> active;
    return why(type, boundOnly, active);
  }

  xpp::String why(QualType type, bool boundOnly, xpp::HashSet<const CXXRecordDecl *> &active) {
    if (type.isNull() || type->isDependentType()) return message("has a dependent type");
    type = type.getCanonicalType();
    if (type->isReferenceType())
      return boundOnly ? xpp::String{} : message("is a borrowed reference");
    if (type->isPointerType() || type->isMemberPointerType())
      return boundOnly ? xpp::String{} : message("is a raw pointer");
    if (const auto *array = ctx.getAsArrayType(type))
      return why(array->getElementType(), boundOnly, active);
    if (type->isArithmeticType() || type->isEnumeralType() || type->isNullPtrType() ||
        type->isVoidType())
      return {};
    const auto *record = type->getAsCXXRecordDecl();
    if (!record)
      return boundOnly ? xpp::String{} : message("has unverified type ", type.getAsString());

    const auto name  = plainName(record);
    const auto value = typeArgument(record, 0);

    // A shared handle is writable unless every operation on its value is atomic
    // and the last owner frees it with the library allocator.
    if (name == "xpp::Arc" && genuine(record) && libraryType(value, "std::atomic") &&
        libraryType(typeArgument(record, 1), "xpp::GlobalAllocator") &&
        why(value, false, active).empty())
      return {};
    if (const auto *bound = boundReason(name)) return message("contains ", bound, name);

    if (genuine(record)) {
      if (httpValue(record)) return {};
      if (ownedText(record) || name == "xpp::Void" || name == "xpp::task::Scope" ||
          ownedSocket(record) || ioResult(record))
        return {};
      if (name == "std::atomic" && !value.isNull() && value->isArithmeticType()) return {};
      if (name == "std::basic_string" && !value.isNull() && value->isAnyCharacterType() &&
          libraryType(typeArgument(record, 1), "std::char_traits") &&
          libraryType(typeArgument(record, 2), "std::allocator"))
        return {};
      if ((name == "std::vector" && libraryType(typeArgument(record, 1), "std::allocator")) ||
          (name == "xpp::Vec" && libraryType(typeArgument(record, 1), "xpp::GlobalAllocator")) ||
          name == "xpp::Option" || name == "xpp::task::Local" || name == "xpp::task::JoinSet")
        return why(value, boundOnly, active);
      // A handle from an opaque source still lacks a checked producer.
      // Report a known local payload before falling back to that diagnostic.
      if (name == "xpp::task::JoinHandle") {
        auto reason = why(value, boundOnly, active);
        if (!reason.empty()) return reason;
      }
    }

    if (isLibrary(record) || !record->hasDefinition() || record->isUnion())
      return boundOnly ? xpp::String{} : message("has unverified type ", name);

    record = record->getDefinition();
    if (!active.insert(record)) return {};
    xpp::String result;
    for (const auto &base : record->bases()) {
      result = why(base.getType(), boundOnly, active);
      if (!result.empty()) break;
    }
    if (result.empty()) {
      for (const auto *field : record->fields()) {
        auto child = why(field->getType(), boundOnly, active);
        if (child.empty()) continue;
        result = message("has field ", name, "::", field->getName(), " that ", child);
        break;
      }
    }
    active.remove(record);
    return result;
  }

  // User-written special members run implicitly, also on cancellation.
  void specialMembers(QualType type) {
    if (type.isNull() || type->isDependentType()) return;
    type = type.getCanonicalType();
    if (const auto *array = ctx.getAsArrayType(type))
      return specialMembers(array->getElementType());
    const auto *record = type->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition()) return;
    record = record->getDefinition();
    if (!membersSeen.insert(record)) return;
    if (const auto *spec = llvm::dyn_cast<ClassTemplateSpecializationDecl>(record))
      for (const auto &arg : spec->getTemplateArgs().asArray())
        if (arg.getKind() == TemplateArgument::Type) specialMembers(arg.getAsType());
    const bool library = isLibrary(record);
    if (!library) {
      for (const auto &base : record->bases())
        specialMembers(base.getType());
      for (const auto *field : record->fields())
        specialMembers(field->getType());
    }
    for (const auto *method : record->methods()) {
      // A user can specialize a destructor independently of the class.
      if (library && (method->getTemplateSpecializationKind() != TSK_ExplicitSpecialization ||
                      genuine(method)))
        continue;
      const auto *ctor = llvm::dyn_cast<CXXConstructorDecl>(method);
      bool special = llvm::isa<CXXDestructorDecl>(method) || method->isCopyAssignmentOperator() ||
                     method->isMoveAssignmentOperator() ||
                     (ctor && (ctor->isDefaultConstructor() || ctor->isCopyOrMoveConstructor()));
      if (!special || !method->isUserProvided()) continue;
      if (library)
        error(method->getMostRecentDecl()->getLocation(), "cannot verify user specialization of '",
              plainName(method), "'");
      else
        function(method, {method->getLocation(), "special member"});
    }
  }

  // ------------------------------------------------------------ functions

  // An explicit template argument can silently wrap a lambda in an unrelated
  // callable. Verify the object the worker will actually invoke.
  bool sameCallable(QualType stored, const Expr *expr) const {
    return ctx.hasSameUnqualifiedType(stored, expr->getType()) ||
           (stored->isFunctionPointerType() &&
            ctx.hasSameType(stored->getPointeeType(), expr->getType()));
  }

  // A task or a callback: a lambda or a named function written in place.
  const FunctionDecl *callable(const Expr *argument, bool retainsClosure = false) {
    const auto *expr = argument->IgnoreUnlessSpelledInSource();
    if (!sameCallable(argument->getType(), expr)) return nullptr;
    const FunctionDecl *target = nullptr;
    if (const auto *lambda = llvm::dyn_cast<LambdaExpr>(expr)) {
      if (lambda->getLambdaClass()->isGenericLambda()) return nullptr;
      captures(lambda);
      target = lambda->getCallOperator();
    } else {
      expr = namedEntry(expr, target);
      // A member function would borrow its object.
      const auto *method = llvm::dyn_cast_or_null<CXXMethodDecl>(target);
      if (method && method->isInstance()) return nullptr;
    }
    if (!target || isLibrary(target) || !target->getDefinition()) return nullptr;
    result(target->getReturnType(), expr->getExprLoc());
    function(target, {expr->getExprLoc(), "task or callback"}, retainsClosure);
    return target;
  }

  template <class... Parts>
  void transferred(QualType type, SourceLocation loc, const Parts &...description) {
    const auto reason = why(type);
    if (!reason.empty())
      error(loc, description..., " ", reason);
    else
      specialMembers(type);
  }

  // The value type of a returned value or a Promise<T> crosses threads.
  void result(QualType type, SourceLocation loc) {
    const auto *record = type->getAsCXXRecordDecl();
    if (record && plainName(record) == "xpp::Promise" && genuine(record)) {
      const auto *spec = llvm::dyn_cast<ClassTemplateSpecializationDecl>(record);
      if (spec) type = spec->getTemplateArgs()[0].getAsType();
    }
    transferred(type, loc, "result");
  }

  void captures(const LambdaExpr *lambda) {
    if (!capturesSeen.insert(lambda)) return;
    for (auto [capture, init] : llvm::zip(lambda->captures(), lambda->capture_inits())) {
      const auto loc = capture.getLocation();
      if (capture.getCaptureKind() == LCK_ByRef || capture.getCaptureKind() == LCK_This) {
        error(loc, "borrowed capture in a migratable task");
      } else if (capture.getCaptureKind() == LCK_StarThis && init) {
        transferred(init->getType(), loc, "captured *this");
      } else if (capture.capturesVariable()) {
        const auto *variable = capture.getCapturedVar();
        // Capturing a reference by copy stores a value in the closure.
        transferred(init ? init->getType() : variable->getType(), loc, "capture '",
                    variable->getName(), "'");
      } else {
        error(loc, "unsupported capture");
      }
    }
  }

  void function(const FunctionDecl *decl, Frame from, bool retainsClosure = false) {
    const FunctionDecl *definition = nullptr;
    const Stmt         *body       = decl->getBody(definition);
    if (!body) {
      error(from.location, "cannot verify function '", plainName(decl), "': no visible definition");
      return;
    }
    if (!seen.insert(definition->getCanonicalDecl())) return;
    llvm::SaveAndRestore<const FunctionDecl *> frame(current, definition);
    stack.push(from);
    auto outer = std::move(live);

    const auto *method = llvm::dyn_cast<CXXMethodDecl>(definition);
    if (const auto *coroutine = llvm::dyn_cast<CoroutineBodyStmt>(body)) {
      const auto *record = definition->getReturnType()->getAsCXXRecordDecl();
      if (!record || plainName(record) != "xpp::Promise" || !genuine(record))
        error(definition->getLocation(), "only xpp::Promise<T> coroutines can be verified");
      if (method && method->isInstance()) {
        const auto *owner = method->getParent();
        if (!owner->isLambda())
          error(definition->getLocation(), "coroutine member function borrows 'this'");
        // ChainPromiseNode destroys its child before its producer closure.
        else if (!owner->field_empty() && !retainsClosure)
          error(definition->getLocation(),
                "coroutine lambda has captures; the closure lifetime cannot be verified");
      }
      for (const auto *param : definition->parameters()) {
        const auto reason = why(param->getType());
        if (!reason.empty())
          error(param->getLocation(), "coroutine parameter '", param->getName(), "' ", reason);
      }
      const auto *promise = coroutine->getPromiseDecl()->getType()->getAsCXXRecordDecl();
      if (!promise || !genuine(promise) || plainName(promise) != "xpp::_::CoroutinePromise")
        error(definition->getLocation(), "cannot verify a user-defined coroutine promise");
      body = coroutine->getBody();
    }
    for (const auto *param : definition->parameters())
      specialMembers(param->getType());
    if (const auto *ctor = llvm::dyn_cast<CXXConstructorDecl>(definition))
      for (const auto *init : ctor->inits())
        walk(init->getInit());
    walk(body);

    live = std::move(outer);
    stack.pop();
  }

  bool transferable(const CXXRecordDecl *record) {
    return why(ctx.getRecordType(record)).empty();
  }

  // A request stores a raw buffer until it completes or the awaiter is
  // destroyed. Only a direct await keeps cancellation inside the lifetime
  // of this particular frame's byte or fixed-size byte array.
  bool frameBuffer(const CallExpr *expr, bool sending) const {
    if (expr != directAwait || expr->getNumArgs() != 2) return false;
    const auto *buffer  = expr->getArg(0)->IgnoreParenImpCasts();
    const auto *address = llvm::dyn_cast<UnaryOperator>(buffer);
    if (address && address->getOpcode() == UO_AddrOf)
      buffer = address->getSubExpr()->IgnoreParens();
    const auto *ref = llvm::dyn_cast<DeclRefExpr>(buffer);
    const auto *var = ref ? llvm::dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
    if (!var || !var->hasLocalStorage() || var->getDeclContext() != current) return false;
    if (sending && !var->hasInit() && !llvm::isa<ParmVarDecl>(var)) return false;
    auto     type     = var->getType();
    uint64_t capacity = 1;
    if (!address) {
      const auto *array = ctx.getAsConstantArrayType(type);
      if (!array) return false;
      type     = array->getElementType();
      capacity = array->getSize().getLimitedValue();
    }
    if (!type->isCharType() || type.isVolatileQualified()) return false;
    const auto length = expr->getArg(1)->getIntegerConstantExpr(ctx);
    return length && !length->isNegative() && length->getLimitedValue() <= capacity;
  }

  void socketCall(const CallExpr *expr, const CXXMethodDecl *method) {
    const auto *call = llvm::dyn_cast<CXXMemberCallExpr>(expr);
    const auto *base = call ? call->getImplicitObjectArgument()->IgnoreParenImpCasts() : nullptr;
    const auto *ref  = llvm::dyn_cast_or_null<DeclRefExpr>(base);
    const auto *var  = ref ? llvm::dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
    if (!var || !var->hasLocalStorage() || var->getType()->isReferenceType() ||
        !ctx.hasSameUnqualifiedType(var->getType(), ctx.getRecordType(method->getParent())))
      return error(expr->getExprLoc(), "socket operation requires an owned socket");
    const auto name = method->getIdentifier() ? method->getName() : llvm::StringRef{};
    if (name == "close" || name == "is_open" || name == "readable" || name == "writable") return;
    if (name == "read" || name == "write" || name == "recv" || name == "send") {
      if (!frameBuffer(expr, name == "write" || name == "send"))
        error(expr->getArg(0)->getExprLoc(),
              "socket buffer requires a direct co_await and a bounded frame-local byte buffer");
      else
        walk(expr->getArg(1));
      return;
    }
    error(expr->getExprLoc(), "cannot verify library call '", plainName(method), "'");
  }

  static bool submittedChild(const Expr *expr) {
    if (!expr) return false;
    const auto *call   = llvm::dyn_cast<CallExpr>(expr->IgnoreUnlessSpelledInSource());
    const auto *target = call ? call->getDirectCallee() : nullptr;
    if (!target || !genuine(target)) return false;
    auto name = plainName(target);
    return name == "xpp::task::spawn" || name == "xpp::task::spawn_blocking" ||
           name == "xpp::task::spawn_local" || name == "xpp::task::Scope::spawn" ||
           name == "xpp::task::Scope::spawn_blocking" ||
           name == "xpp::task::Scope::spawn_service" || name == "xpp::task::Scope::spawn_local" ||
           name == "xpp::task::Scope::spawn_local_service";
  }

  static bool localHandle(const VarDecl *var) {
    return var && var->hasLocalStorage() && libraryType(var->getType(), "xpp::task::JoinHandle") &&
           submittedChild(var->getInit());
  }

  bool checkedChild(const Expr *expr) const {
    const auto *base = expr->IgnoreUnlessSpelledInSource();
    if (submittedChild(base)) return true;
    const auto *ref = llvm::dyn_cast<DeclRefExpr>(base);
    const auto *var = ref ? llvm::dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
    return localHandle(var) && var->getDeclContext() == current;
  }

  bool trusted(const FunctionDecl *decl) {
    if (!genuine(decl)) return false;
    const auto name = plainName(decl);
    if (httpBoundary && name == "xpp::Ok::operator()" && decl->getNumParams() == 1)
      return libraryType(decl->getParamDecl(0)->getType().getNonReferenceType(),
                         "xpp::http::Response");
    if (httpBoundary && name == "xpp::http::Response::ok") {
      if (decl->getNumParams() == 0) return true;
      if (decl->getNumParams() != 1) return false;
      const auto param = decl->getParamDecl(0)->getType();
      return (param->isPointerType() && param->getPointeeType()->isCharType() &&
              param->getPointeeType().isConstQualified()) ||
             libraryType(param, "xpp::String");
    }
    if (name == "std::move" || name == "std::forward") return decl->getNumParams() == 1;
    if (name == "xpp::after" || name == "xpp::resolve" || name == "xpp::Promise::then" ||
        name == "xpp::priority" || name == "xpp::task::yield_now" ||
        name == "xpp::task::consume_budget" || name == "xpp::task::cancelled" ||
        name == "xpp::task::is_cancelled" || name == "xpp::sys::Mutex::lock" ||
        name == "xpp::sys::Mutex::try_lock" || name == "xpp::sys::MutexGuard::operator*" ||
        name == "xpp::sys::MutexGuard::operator->")
      return true;
    const auto *method = llvm::dyn_cast<CXXMethodDecl>(decl);
    if (!method) return false;
    // Only atomic contents make an Arc transferable, so no plain write escapes.
    if (name == "xpp::Arc::operator*" || name == "xpp::Arc::operator->")
      return transferable(method->getParent());
    // Take the suffix after the declaring class, including the complete
    // spelling of conversion operators whose type has its own qualifiers.
    const auto owner  = plainName(method->getParent());
    const auto member = view(name).drop_front(owner.len() + 2);
    if (owner == "xpp::task::Scope")
      return member == "cancel" || member == "abort" || member == "is_cancelled";
    if (owner == "xpp::task::JoinSet")
      return transferable(method->getParent()) && (member == "join_next" || member == "abort_all" ||
                                                   member == "size" || member == "empty");
    if (owner == "xpp::task::Local") return member == "get" && transferable(method->getParent());
    if (owner == "xpp::Option")
      return transferable(method->getParent()) &&
             (member == "is_some" || member == "is_none" || member == "operator bool" ||
              member == "unwrap_or");
    if (ioResult(method->getParent()))
      return member == "is_ok" || member == "is_err" || member == "operator bool" ||
             member == "unwrap";
    if (owner == "std::atomic" || owner == "std::__atomic_base") {
      const auto value = typeArgument(method->getParent(), 0);
      return !value.isNull() && value->isArithmeticType();
    }
    if (owner == "xpp::String" || owner == "xpp::Vec")
      return transferable(method->getParent()) &&
             (member == "len" || member == "size" || member == "empty" || member == "capacity" ||
              member == "char_len" || member == "operator[]");
    if (ownedText(method->getParent()))
      return transferable(method->getParent()) && (member == "len" || member == "empty");
    if (owner == "std::basic_string")
      return transferable(method->getParent()) &&
             (member == "size" || member == "length" || member == "empty" ||
              member == "operator[]" || member == "at" || member == "front" || member == "back");
    if (owner != "std::vector" || !transferable(method->getParent())) return false;
    for (const char *allowed : {"size", "empty", "operator[]", "at", "front", "back", "push_back",
                                "pop_back", "reserve", "clear"})
      if (member == allowed) return true;
    return false;
  }

  // Templates in the standard library call whatever their arguments provide,
  // for example user iterators or conversions. Only pass them plain values,
  // library values and the container's own element type.
  void standardArguments(const CXXRecordDecl *owner, llvm::ArrayRef<const Expr *> arguments) {
    const auto *spec = llvm::dyn_cast<ClassTemplateSpecializationDecl>(owner);
    for (const auto *argument : arguments) {
      if (llvm::isa<CXXDefaultArgExpr>(argument)) continue;
      QualType type = argument->getType().getCanonicalType();
      while (true) {
        if (type->isPointerType())
          type = type->getPointeeType().getCanonicalType();
        else if (const auto *array = ctx.getAsArrayType(type))
          type = array->getElementType().getCanonicalType();
        else
          break;
      }
      type               = type.getUnqualifiedType();
      const auto *record = type->getAsCXXRecordDecl();
      if (!record || record->getCanonicalDecl() == owner->getCanonicalDecl() || isLibrary(record))
        continue;
      bool element = false;
      if (spec)
        for (const auto &arg : spec->getTemplateArgs().asArray())
          element |= arg.getKind() == TemplateArgument::Type &&
                     arg.getAsType().getCanonicalType().getUnqualifiedType() == type;
      if (!element)
        error(argument->getExprLoc(), "cannot verify what the standard library does with '",
              plainName(record), "'");
    }
  }

  // Both then() and select() retain the handler until its child completes.
  void continuation(const Expr *argument, QualType value) {
    const auto *callback = argument->IgnoreUnlessSpelledInSource();
    const auto *target   = callable(argument, true);
    if (!target || value.isNull())
      return error(callback->getExprLoc(), "cannot verify this callback");
    const bool none = value->isVoidType();
    if (target->isVariadic() || target->getNumParams() != (none ? 0u : 1u) ||
        (!none && !sameValue(value, target->getParamDecl(0)->getType())))
      error(callback->getExprLoc(), "callback needs an unverified conversion of its argument");
    else if (!none && target->getParamDecl(0)->getType()->isReferenceType())
      error(target->getParamDecl(0)->getLocation(), "callback parameter is a borrowed reference");
  }

  void scopeBody(const Expr *argument) {
    const auto *target = callable(argument, true);
    if (!target || target->isVariadic() || target->getNumParams() != 1 ||
        !libraryType(target->getParamDecl(0)->getType().getNonReferenceType(), "xpp::task::Scope"))
      return error(argument->getExprLoc(), "scope body must accept a task::Scope by value");
    const auto *param = target->getParamDecl(0);
    if (param->getType()->isReferenceType())
      error(param->getLocation(), "scope parameter is a borrowed reference");
  }

  // Only unwrap a pair constructed at the selection site. A stored pair can
  // hide a different callback, and either branch may win after migration.
  void selectBranch(const Expr *argument) {
    const auto *pair = llvm::dyn_cast<CallExpr>(argument->IgnoreUnlessSpelledInSource());
    const auto *make = pair ? pair->getDirectCallee() : nullptr;
    if (!make || !genuine(make) || plainName(make) != "xpp::make_pair" || pair->getNumArgs() != 2 ||
        !libraryType(pair->getType(), "xpp::Pair") ||
        !ctx.hasSameUnqualifiedType(argument->getType(), pair->getType()))
      return error(argument->getExprLoc(), "cannot verify this select branch");
    const auto *record   = pair->getType()->getAsCXXRecordDecl();
    const auto *input    = pair->getArg(0);
    const auto *handler  = pair->getArg(1);
    const auto  stored   = typeArgument(record, 0);
    const auto  callback = typeArgument(record, 1);
    if ((!libraryType(stored, "xpp::Promise") && !libraryType(stored, "xpp::_::PriorityInput")) ||
        !ctx.hasSameUnqualifiedType(stored, input->getType()) || callback.isNull() ||
        !sameCallable(callback, handler))
      return error(argument->getExprLoc(), "cannot verify this select branch");
    specialMembers(pair->getType());
    walk(input);
    walk(handler);
    continuation(handler, typeArgument(stored->getAsCXXRecordDecl(), 0));
  }

  void call(const CallExpr *expr) {
    const auto *callee = expr->getCallee()->IgnoreParenImpCasts();
    const auto *target = expr->getDirectCallee();
    if (llvm::isa<CXXPseudoDestructorExpr>(callee)) {
      walk(callee);
    } else if (!target) {
      error(expr->getExprLoc(), "cannot verify an indirect call");
      walk(callee);
    } else if (const auto *member = llvm::dyn_cast<MemberExpr>(callee)) {
      memberBase(member);
    }
    const auto *method = llvm::dyn_cast_or_null<CXXMethodDecl>(target);
    if (method && genuine(method) && ownedSocket(method->getParent()))
      return socketCall(expr, method);
    if (target && plainName(target) == "xpp::select" && genuine(target)) {
      for (const auto *branch : expr->arguments())
        selectBranch(branch);
      return result(expr->getType(), expr->getExprLoc());
    }
    // HTTP dispatch entries are checked on their own by Finder.
    if (target && genuine(target) && plainName(target) == "xpp::http::dispatch") return;
    for (const auto *argument : expr->arguments())
      walk(argument);
    if (!target) return;

    if (expr->getType()->isPointerType() &&
        !(llvm::isa<CXXOperatorCallExpr>(expr) && target->getOverloadedOperator() == OO_Arrow))
      error(expr->getExprLoc(), "cannot verify a raw pointer returned by a call");
    specialMembers(expr->getType());
    // A Promise<T> carries its T to wherever the task resumes.
    const auto *returned = expr->getType()->getAsCXXRecordDecl();
    if (returned && plainName(returned) == "xpp::Promise")
      result(expr->getType(), expr->getExprLoc());
    // Nested submissions are checked on their own.
    const auto kind = entryKind(target);
    if ((kind == Entry::Submission || kind == Entry::Placed) && fromXpp(target)) return;
    const auto *member = llvm::dyn_cast<MemberExpr>(callee);
    if (method && method->isVirtual() && !(member && member->hasQualifier())) {
      error(expr->getExprLoc(), "cannot verify a virtual call");
      return;
    }
    if (isLibrary(target)) {
      // Local spawns stay out of Finder. A checked parent can move or
      // finish before its child, so its child must own the submitted state.
      const auto name = plainName(target);
      if (localEntry(name) && genuine(target)) {
        stack.push({expr->getExprLoc(), "local task submission"});
        task({expr->getArgs(), expr->getNumArgs()}, true);
        stack.pop();
        return;
      }
      if (genuine(target)) {
        if ((name == "xpp::task::JoinHandle::join" || name == "xpp::task::JoinHandle::detach" ||
             name == "xpp::task::JoinHandle::cancel" || name == "xpp::task::JoinHandle::abort" ||
             name == "xpp::task::JoinHandle::is_finished") &&
            llvm::isa<CXXMemberCallExpr>(expr) &&
            checkedChild(llvm::cast<CXXMemberCallExpr>(expr)->getImplicitObjectArgument()))
          return;
        if (name == "xpp::task::scope" || name == "xpp::task::scope_for")
          return scopeBody(expr->getArg(name == "xpp::task::scope" ? 0 : 1));
        if (name == "xpp::task::Local::with" && method && transferable(method->getParent()))
          return continuation(expr->getArg(1), ctx.VoidTy);
      }
      if (!trusted(target)) {
        error(expr->getExprLoc(), "cannot verify library call '", name, "'");
      } else if (method && name == "xpp::Promise::then") {
        continuation(expr->getArg(0), typeArgument(method->getParent(), 0));
      } else if (method && name.starts_with("std::")) {
        llvm::ArrayRef<const Expr *> arguments(expr->getArgs(), expr->getNumArgs());
        if (llvm::isa<CXXOperatorCallExpr>(expr)) arguments = arguments.drop_front();
        standardArguments(method->getParent(), arguments);
      }
      return;
    }
    if (target->getReturnType()->isReferenceType() && !target->isDefaulted())
      error(expr->getExprLoc(), "cannot verify a borrowed return value");
    if (method && (method->isImplicit() || method->isDefaulted()) && !method->hasBody()) return;
    function(target, {expr->getExprLoc(), "call to", target});
  }

  void construct(const CXXConstructExpr *expr) {
    const auto *ctor   = expr->getConstructor();
    const auto *record = ctor->getParent();
    for (const auto *argument : expr->arguments())
      walk(argument);
    specialMembers(expr->getType());
    if (ctor->isInheritingConstructor()) {
      error(expr->getExprLoc(), "cannot verify an inherited constructor");
      return;
    }
    if (isLibrary(record)) {
      const auto name = plainName(record);
      if (genuine(record)) {
        if (name == "xpp::Result" && httpValue(record) && ctor->getNumParams() == 1) {
          const auto carrier = ctor->getParamDecl(0)->getType();
          if (libraryType(carrier, "xpp::_::OkResult") &&
              libraryType(typeArgument(carrier->getAsCXXRecordDecl(), 0), "xpp::http::Response"))
            return;
        }
        if ((name == "xpp::Promise" || name == "xpp::task::JoinHandle" || ioResult(record)) &&
            ctor->isMoveConstructor())
          return;
        if (name == "xpp::Void" || name == "xpp::sys::MutexGuard" ||
            (name == "xpp::task::Scope" && ctor->isCopyOrMoveConstructor()) ||
            (name == "xpp::task::JoinSet" && transferable(record)) ||
            (name == "xpp::Option" && transferable(record)))
          return;
        if ((name == "std::lock_guard" || name == "std::unique_lock") &&
            libraryType(typeArgument(record, 0), "std::mutex"))
          return;
        if (name == "std::allocator" || name == "std::initializer_list" ||
            ((name == "std::basic_string" || name == "std::vector" || name == "std::atomic") &&
             transferable(record))) {
          standardArguments(record, {expr->getArgs(), expr->getNumArgs()});
          return;
        }
        // Handing an existing handle on, never creating or borrowing one.
        if ((ownedSocket(record) || ownedText(record) || name == "xpp::Arc" || name == "xpp::Vec" ||
             name == "xpp::task::Local" || httpValue(record)) &&
            (ctor->isDefaultConstructor() || ctor->isCopyOrMoveConstructor()) &&
            transferable(record))
          return;
      }
      error(expr->getExprLoc(), "cannot verify construction of library type '", name, "'");
      return;
    }
    if (ctor->isTrivial() || ((ctor->isImplicit() || ctor->isDefaulted()) && !ctor->hasBody()))
      return;
    function(ctor, {expr->getExprLoc(), "constructor of", record});
  }

  // ----------------------------------------------------------- statements

  void global(const VarDecl *var, SourceLocation loc) {
    const auto  type   = var->getType().getCanonicalType();
    const auto *record = type->getAsCXXRecordDecl();
    const auto  name   = record ? plainName(record) : xpp::String{};
    if (var->getTLSKind() == VarDecl::TLS_None) {
      // A const Local is an immutable key. Each task owns its bindings.
      const auto *element = ctx.getBaseElementType(type).getTypePtr();
      if (type.isConstQualified() &&
          (genuine(var) || element->isArithmeticType() || element->isEnumeralType() ||
           (name == "xpp::task::Local" && genuine(record) && transferable(record))))
        return;
      if (name == "xpp::sys::Mutex" && genuine(record)) {
        const auto *spec = llvm::dyn_cast<ClassTemplateSpecializationDecl>(record);
        if (spec && why(spec->getTemplateArgs()[0].getAsType()).empty()) return;
      }
      if ((name == "std::mutex" && genuine(record)) || (name == "std::atomic" && why(type).empty()))
        return;
    }
    error(loc, "access to unsynchronized global or thread_local '", var->getName(), "'");
  }

  void temporaries(const Stmt *stmt) {
    if (!stmt) return;
    if (const auto *lambda = llvm::dyn_cast<LambdaExpr>(stmt)) {
      for (const auto *init : lambda->capture_inits())
        temporaries(init);
      return;
    }
    // The lowered awaiter contains more uses of the same operand.
    if (const auto *await = llvm::dyn_cast<CoawaitExpr>(stmt))
      return temporaries(await->getOperand());
    if (const auto *def = llvm::dyn_cast<CXXDefaultArgExpr>(stmt))
      return temporaries(def->getExpr());
    if (const auto *def = llvm::dyn_cast<CXXDefaultInitExpr>(stmt))
      return temporaries(def->getExpr());
    if (const auto *bind = llvm::dyn_cast<CXXBindTemporaryExpr>(stmt)) {
      const auto reason = why(bind->getType(), true);
      if (!reason.empty())
        error(bind->getExprLoc(), "temporary may survive suspension; it ", reason);
    }
    for (const auto *child : stmt->children())
      temporaries(child);
  }

  // operator co_await extracts the node before suspending. This exemption
  // applies to the consumed operand at this point only. A different await
  // could still run on a path where the promise was never consumed.
  const VarDecl *consumedPromise() const {
    const auto *move = llvm::dyn_cast<CallExpr>(directAwait);
    if (!move || move->getNumArgs() != 1) return nullptr;
    const auto *target = move->getDirectCallee();
    if (!target || plainName(target) != "std::move" || !genuine(target)) return nullptr;
    const auto *ref = llvm::dyn_cast<DeclRefExpr>(move->getArg(0)->IgnoreParenImpCasts());
    const auto *var = ref ? llvm::dyn_cast<VarDecl>(ref->getDecl()) : nullptr;
    if (!var || !var->hasInit() || var->getDeclContext() != current ||
        !libraryType(var->getType(), "xpp::Promise"))
      return nullptr;
    // The initializer has already been walked, including the body and
    // captures of any producer and every continuation.
    const auto *source = llvm::dyn_cast<CallExpr>(var->getInit()->IgnoreUnlessSpelledInSource());
    return source && source->isPRValue() && source->getDirectCallee() ? var : nullptr;
  }

  void suspension(SourceLocation loc) {
    const auto *consumed = consumedPromise();
    for (const auto &local : live) {
      if (local.first == consumed) continue;
      error(loc, "'", local.first->getName(), "' may survive suspension; it ", local.second);
      report(local.first->getLocation(), DiagnosticsEngine::Note, "declared here");
    }
  }

  void variable(const VarDecl *var) {
    if (!var || !var->hasLocalStorage()) return;
    specialMembers(var->getType());
    if (localHandle(var)) return;
    if (var->getType()->isPointerType() || var->getType()->isReferenceType())
      error(var->getLocation(), "cannot verify local borrow '", var->getName(), "'");
    auto reason = why(var->getType());
    if (!reason.empty()) live.push({var, std::move(reason)});
  }

  void memberBase(const MemberExpr *member) {
    const auto *base = member->getBase()->IgnoreParenImpCasts();
    if (member->isArrow() && !llvm::isa<CXXThisExpr>(base)) {
      const auto *op = llvm::dyn_cast<CXXOperatorCallExpr>(base);
      if (!op || op->getOperator() != OO_Arrow)
        error(member->getMemberLoc(), "cannot verify member access through a raw pointer");
    }
    walk(member->getBase());
  }

  void checkCast(const CastExpr *cast) {
    switch (cast->getCastKind()) {
    case CK_BitCast:
    case CK_LValueBitCast:
    case CK_IntegralToPointer:
    case CK_PointerToIntegral:
    case CK_BaseToDerived:
      return error(cast->getExprLoc(), "cannot verify a cast that may hide a borrow");
    default:
      if (llvm::isa<CXXConstCastExpr, CXXReinterpretCastExpr>(cast))
        error(cast->getExprLoc(), "cannot verify a cast that may hide a borrow");
    }
  }

  // Lexical scopes over-approximate the lifetime of every automatic variable.
  void walk(const Stmt *stmt) {
    if (!stmt) return;
    if (const auto *decls = llvm::dyn_cast<DeclStmt>(stmt)) {
      for (const auto *decl : decls->decls()) {
        const auto *var = llvm::dyn_cast<VarDecl>(decl);
        if (!var) continue;
        if (var->isStaticLocal()) global(var, var->getLocation());
        if (const char *reason = hiddenCode(var)) error(var->getLocation(), reason);
        walk(var->getInit());
        variable(var);
        // Tuple-like structured bindings call get<I>() for each name.
        if (const auto *names = llvm::dyn_cast<DecompositionDecl>(var))
          for (const auto *binding : names->bindings())
            if (const auto *holder = binding->getHoldingVar()) {
              walk(holder->getInit());
              variable(holder);
            }
      }
      return;
    }
    // A label does not open a scope: keep what its statement declares.
    if (const auto *label = llvm::dyn_cast<LabelStmt>(stmt)) return walk(label->getSubStmt());
    if (const auto *label = llvm::dyn_cast<SwitchCase>(stmt)) return walk(label->getSubStmt());

    const auto mark = live.size();
    if (const auto *await = llvm::dyn_cast<CoawaitExpr>(stmt)) {
      const auto *operand = await->getOperand();
      const auto *record  = operand->getType()->getAsCXXRecordDecl();
      if (!record || !genuine(record) ||
          (plainName(record) != "xpp::Promise" &&
           !(plainName(record) == "xpp::task::JoinHandle" && checkedChild(operand))))
        error(await->getKeywordLoc(), "expected an xpp::Promise<T> or checked task handle");
      // A user operator co_await would be preferred over the library template.
      const auto *awaiter      = llvm::dyn_cast<CallExpr>(await->getCommonExpr()->IgnoreImplicit());
      const auto *function     = awaiter ? awaiter->getDirectCallee() : nullptr;
      const bool  genuineAwait = function && genuine(function) &&
                                (plainName(function) == "xpp::operator co_await" ||
                                 plainName(function) == "xpp::task::operator co_await");
      if (!genuineAwait)
        error(await->getKeywordLoc(), "cannot verify this operator co_await");
      else if (!libraryType(awaiter->getType(), "xpp::PromiseAwaiter"))
        error(await->getKeywordLoc(), "cannot verify a user-defined PromiseAwaiter");
      llvm::SaveAndRestore<const Expr *> awaiting(directAwait,
                                                  operand->IgnoreImplicit()->IgnoreParens());
      walk(operand);
      suspension(await->getKeywordLoc());
    } else if (llvm::isa<CoyieldExpr>(stmt)) {
      error(stmt->getBeginLoc(), "cannot verify co_yield");
    } else if (const auto *ret = llvm::dyn_cast<CoreturnStmt>(stmt)) {
      // Walk what return_value() receives, including conversions to T.
      const Expr *promise = ret->getPromiseCall();
      if (const auto *clean = llvm::dyn_cast_or_null<ExprWithCleanups>(promise))
        promise = clean->getSubExpr();
      const auto *call = llvm::dyn_cast_or_null<CallExpr>(promise);
      if (call && call->getNumArgs()) {
        for (const auto *argument : call->arguments())
          walk(argument);
      } else {
        // return_void() takes no argument, but co_return may evaluate one.
        walk(ret->getOperand());
      }
    } else if (const auto *thrown = llvm::dyn_cast<CXXThrowExpr>(stmt)) {
      // unhandled_exception() can hand the exception and its destructor
      // to a different worker or to the consumer of join().
      if (const auto *value = thrown->getSubExpr()) {
        transferred(value->getType(), thrown->getThrowLoc(), "exception object");
        walk(value);
      } else {
        error(thrown->getThrowLoc(), "cannot verify a rethrown exception");
      }
    } else if (const auto *expr = llvm::dyn_cast<CallExpr>(stmt)) {
      call(expr);
    } else if (const auto *expr = llvm::dyn_cast<CXXConstructExpr>(stmt)) {
      construct(expr);
    } else if (const auto *lambda = llvm::dyn_cast<LambdaExpr>(stmt)) {
      // The body is checked where the lambda is called or handed to then().
      captures(lambda);
      for (const auto *init : lambda->capture_inits())
        walk(init);
    } else if (llvm::isa<CXXNewExpr>(stmt) || llvm::isa<CXXDeleteExpr>(stmt)) {
      error(stmt->getBeginLoc(), "cannot verify new or delete");
    } else if (llvm::isa<AsmStmt>(stmt)) {
      error(stmt->getBeginLoc(), "cannot verify inline assembly");
    } else if (const auto *def = llvm::dyn_cast<CXXDefaultArgExpr>(stmt)) {
      walk(def->getExpr());
    } else if (const auto *def = llvm::dyn_cast<CXXDefaultInitExpr>(stmt)) {
      walk(def->getExpr());
    } else if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(stmt)) {
      if (const auto *var = llvm::dyn_cast<VarDecl>(ref->getDecl())) {
        // A lambda can refer to a static local declared outside the checked body.
        if (var->hasGlobalStorage()) global(var, ref->getLocation());
      } else if (llvm::isa<FunctionDecl>(ref->getDecl())) {
        if (!callable(ref)) error(ref->getLocation(), "cannot verify this function reference");
      }
    } else if (const auto *member = llvm::dyn_cast<MemberExpr>(stmt)) {
      if (const auto *var = llvm::dyn_cast<VarDecl>(member->getMemberDecl()))
        global(var, member->getMemberLoc());
      if (const auto *field = llvm::dyn_cast<FieldDecl>(member->getMemberDecl()))
        if (field->getType()->isReferenceType() || field->getType()->isPointerType())
          error(member->getMemberLoc(), "cannot verify access through borrowed field '",
                field->getName(), "'");
      memberBase(member);
    } else if (const auto *trait = llvm::dyn_cast<UnaryExprOrTypeTraitExpr>(stmt)) {
      // Unevaluated, except for the bounds of a variable length array.
      if (trait->getTypeOfArgument()->isVariablyModifiedType())
        error(trait->getExprLoc(), "cannot verify a variable length array");
    } else {
      if (const auto *bind = llvm::dyn_cast<CXXBindTemporaryExpr>(stmt))
        specialMembers(bind->getType());
      if (const auto *cast = llvm::dyn_cast<CastExpr>(stmt)) checkCast(cast);
      if (const auto *unary = llvm::dyn_cast<UnaryOperator>(stmt)) {
        if (unary->getOpcode() == UO_Deref)
          error(unary->getOperatorLoc(), "cannot verify a raw pointer dereference");
        if (unary->getOpcode() == UO_AddrOf && !unary->getSubExpr()->getType()->isFunctionType())
          error(unary->getOperatorLoc(), "cannot verify an escaping address");
      }
      if (const auto *element = llvm::dyn_cast<ArraySubscriptExpr>(stmt))
        if (!element->getBase()->IgnoreParenImpCasts()->getType()->isArrayType())
          error(element->getExprLoc(), "cannot verify indexing through a raw pointer");
      walk(arrayFiller(stmt));
      if (const auto *clean = llvm::dyn_cast<ExprWithCleanups>(stmt))
        if (containsAwait(clean)) temporaries(clean);
      if (const auto *handler = llvm::dyn_cast<CXXCatchStmt>(stmt))
        variable(handler->getExceptionDecl());
      for (const auto *child : stmt->children())
        walk(child);
    }
    live.truncate(mark);
  }
};

// A condvar predicate runs while a guard is released, on whichever thread
// releases it. It may only read the protected value and immutable settings.
class Predicate : Reporter {
public:
  Predicate(ASTContext &context, SourceLocation site)
      : Reporter(context, site, "condvar predicate registered here") {}

  // The library checks the signature; this checks captures and the body.
  void check(const Expr *expr) {
    const auto *entry  = expr->IgnoreUnlessSpelledInSource();
    const auto *lambda = llvm::dyn_cast<LambdaExpr>(entry);
    if (!lambda || lambda->getLambdaClass()->isGenericLambda()) {
      error(entry->getExprLoc(), "cannot verify the condvar predicate: write a lambda here");
      return;
    }
    captures(lambda);
    function(lambda->getCallOperator(), {entry->getExprLoc(), "condvar predicate"});
  }

private:
  xpp::HashSet<const FunctionDecl *>  seen;
  xpp::HashSet<const CXXRecordDecl *> destroyed;

  void captures(const LambdaExpr *lambda) {
    for (const auto &capture : lambda->captures()) {
      const auto loc = capture.getLocation();
      if (capture.getCaptureKind() != LCK_ByCopy || !capture.capturesVariable()) {
        error(loc, "condvar predicate must capture plain values by copy");
        continue;
      }
      const auto *variable = capture.getCapturedVar();
      if (!setting(variable->getType()))
        error(loc, "capture '", variable->getName(),
              "' is not an immutable value of numbers, enums and plain structs");
    }
  }

  bool setting(QualType type) {
    type = type.getCanonicalType();
    if (const auto *array = ctx.getAsConstantArrayType(type))
      return setting(array->getElementType());
    if (type->isArithmeticType() || type->isEnumeralType()) return true;
    const auto *record = type->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition() || record->isUnion() || isLibrary(record) ||
        !type.isTriviallyCopyableType(ctx))
      return false;
    record = record->getDefinition();
    for (const auto &base : record->bases())
      if (!setting(base.getType())) return false;
    for (const auto *field : record->fields())
      if (field->isMutable() || !setting(field->getType())) return false;
    return true;
  }

  static bool nothrow(const FunctionDecl *decl) {
    const auto *proto = decl->getType()->getAs<FunctionProtoType>();
    if (!proto) return false;
    // An unresolved destructor specification is the implicit noexcept.
    if (isUnresolvedExceptionSpec(proto->getExceptionSpecType()))
      return llvm::isa<CXXDestructorDecl>(decl);
    return proto->isNothrow();
  }

  void function(const FunctionDecl *decl, Frame from) {
    const FunctionDecl *definition = nullptr;
    const Stmt         *body       = decl->getBody(definition);
    if (!body) {
      error(from.location, "cannot verify function '", plainName(decl), "': no visible definition");
      return;
    }
    if (!seen.insert(definition->getCanonicalDecl())) return;
    stack.push(from);
    if (!nothrow(definition))
      error(definition->getLocation(), "condvar predicate may throw: '", plainName(definition),
            "' is not noexcept");
    if (const auto *ctor = llvm::dyn_cast<CXXConstructorDecl>(definition))
      for (const auto *init : ctor->inits())
        walk(init->getInit(), definition);
    walk(body, definition);
    stack.pop();
  }

  static bool isThis(const Expr *expr) {
    return llvm::isa<CXXThisExpr>(expr->IgnoreParenImpCasts());
  }

  // Storage owned by the current call, so writing it is invisible outside.
  static bool isOwn(const Expr *expr, const FunctionDecl *current) {
    expr = expr->IgnoreParens();
    if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(expr)) {
      const auto *var = llvm::dyn_cast<VarDecl>(ref->getDecl());
      return var && var->hasLocalStorage() && !var->getType()->isReferenceType() &&
             var->getDeclContext() == current;
    }
    if (const auto *member = llvm::dyn_cast<MemberExpr>(expr)) {
      const auto *field = llvm::dyn_cast<FieldDecl>(member->getMemberDecl());
      return field && !member->isArrow() && !field->getType()->isReferenceType() &&
             isOwn(member->getBase(), current);
    }
    if (const auto *element = llvm::dyn_cast<ArraySubscriptExpr>(expr)) {
      const auto *base = element->getBase()->IgnoreParenImpCasts();
      return base->getType()->isArrayType() && isOwn(base, current);
    }
    return false;
  }

  void global(const VarDecl *var, SourceLocation loc) {
    const auto type = var->getType();
    if (var->getTLSKind() == VarDecl::TLS_None && !type.isVolatileQualified() &&
        ((var->isConstexpr() && setting(type)) ||
         (type.isConstQualified() && (type->isArithmeticType() || type->isEnumeralType()))))
      return;
    error(loc, "condvar predicate reads or writes external state '", var->getName(), "'");
  }

  void destroy(QualType type, SourceLocation loc) {
    type = type.getCanonicalType();
    if (const auto *array = ctx.getAsArrayType(type)) return destroy(array->getElementType(), loc);
    const auto *record = type->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition()) return;
    record = record->getDefinition();
    if (record->hasTrivialDestructor() || !destroyed.insert(record)) return;
    if (isLibrary(record)) {
      error(loc, "condvar predicate cannot verify the destructor of '", plainName(record), "'");
      return;
    }
    const auto *dtor = record->getDestructor();
    if (dtor && dtor->isUserProvided()) function(dtor, {loc, "destructor"});
    for (const auto &base : record->bases())
      destroy(base.getType(), loc);
    for (const auto *field : record->fields())
      destroy(field->getType(), loc);
  }

  // Observers of library containers that neither write, lock nor throw.
  bool observer(const FunctionDecl *decl) const {
    const auto *method = llvm::dyn_cast<CXXMethodDecl>(decl);
    if (!method || !method->isConst() || !nothrow(method) || !genuine(method)) return false;
    const auto name = plainName(method);
    for (const char *allowed :
         {"xpp::Vec::len", "xpp::Vec::size", "xpp::Vec::empty", "xpp::Vec::capacity",
          "xpp::Option::is_some", "xpp::Option::is_none", "std::vector::size", "std::vector::empty",
          "std::basic_string::size", "std::basic_string::length", "std::basic_string::empty"})
      if (name == allowed) return true;
    return false;
  }

  void call(const CallExpr *expr, const FunctionDecl *current) {
    const auto *callee = expr->getCallee()->IgnoreParenImpCasts();
    const auto *target = expr->getDirectCallee();
    const auto *member = llvm::dyn_cast<MemberExpr>(callee);
    if (llvm::isa<CXXPseudoDestructorExpr>(callee)) return walk(callee, current);
    if (!target) return error(expr->getExprLoc(), "cannot verify an indirect call");
    if (member) {
      if (member->isArrow() && !isThis(member->getBase()))
        error(member->getMemberLoc(), "condvar predicate reads through a pointer");
      walk(member->getBase(), current);
    }
    for (const auto *argument : expr->arguments())
      walk(argument, current);
    const auto *method = llvm::dyn_cast<CXXMethodDecl>(target);
    if (method && method->isVirtual() && !(member && member->hasQualifier()))
      return error(expr->getExprLoc(), "cannot verify a virtual call");
    const auto *op = llvm::dyn_cast<CXXOperatorCallExpr>(expr);
    if (op && method && op->isAssignmentOp() && !isOwn(op->getArg(0), current))
      error(expr->getExprLoc(), "condvar predicate writes outside its own locals");
    if (isLibrary(target)) {
      if (!observer(target))
        error(expr->getExprLoc(), "condvar predicate cannot verify library call '",
              plainName(target), "'");
      return;
    }
    if (method && method->isTrivial()) return;
    function(target, {expr->getExprLoc(), "call to", target});
  }

  void construct(const CXXConstructExpr *expr, const FunctionDecl *current) {
    const auto *ctor = expr->getConstructor();
    for (const auto *argument : expr->arguments())
      walk(argument, current);
    destroy(expr->getType(), expr->getExprLoc());
    if (ctor->isInheritingConstructor())
      return error(expr->getExprLoc(), "cannot verify an inherited constructor");
    if (ctor->isTrivial()) return;
    if (isLibrary(ctor->getParent()))
      return error(expr->getExprLoc(), "condvar predicate cannot verify construction of '",
                   plainName(ctor->getParent()), "'");
    function(ctor, {expr->getExprLoc(), "constructor of", ctor->getParent()});
  }

  void walk(const Stmt *stmt, const FunctionDecl *current) {
    if (!stmt) return;
    const auto loc = stmt->getBeginLoc();
    if (const auto *expr = llvm::dyn_cast<Expr>(stmt))
      if (expr->getType().isVolatileQualified())
        return error(expr->getExprLoc(), "condvar predicate accesses volatile state");
    if (llvm::isa<CXXThrowExpr>(stmt)) return error(loc, "condvar predicate may throw");
    if (llvm::isa<CXXTryStmt, CoroutineBodyStmt, CoawaitExpr, CoyieldExpr, CXXNewExpr,
                  CXXDeleteExpr, AsmStmt, LambdaExpr, CXXDynamicCastExpr, CXXTypeidExpr,
                  AtomicExpr>(stmt))
      return error(loc, "cannot verify this operation in a condvar predicate");
    if (const auto *trait = llvm::dyn_cast<UnaryExprOrTypeTraitExpr>(stmt)) {
      if (trait->getTypeOfArgument()->isVariablyModifiedType())
        error(loc, "cannot verify a variable length array");
      return;
    }
    if (llvm::isa<CXXNoexceptExpr>(stmt)) return;
    if (const auto *decls = llvm::dyn_cast<DeclStmt>(stmt)) {
      for (const auto *decl : decls->decls()) {
        const auto *var = llvm::dyn_cast<VarDecl>(decl);
        if (!var) continue;
        if (llvm::isa<DecompositionDecl>(var))
          error(var->getLocation(), "cannot verify a structured binding in a condvar predicate");
        if (const char *reason = hiddenCode(var)) error(var->getLocation(), reason);
        if (!var->hasLocalStorage())
          global(var, var->getLocation());
        else if (!var->getType()->isReferenceType())
          destroy(var->getType(), var->getLocation());
        walk(var->getInit(), current);
      }
      return;
    }
    if (const auto *ref = llvm::dyn_cast<DeclRefExpr>(stmt)) {
      if (const auto *var = llvm::dyn_cast<VarDecl>(ref->getDecl())) {
        if (var->hasGlobalStorage()) global(var, ref->getLocation());
      } else if (llvm::isa<FunctionDecl>(ref->getDecl())) {
        error(ref->getLocation(), "cannot verify this function reference");
      }
      return;
    }
    if (const auto *member = llvm::dyn_cast<MemberExpr>(stmt)) {
      if (const auto *var = llvm::dyn_cast<VarDecl>(member->getMemberDecl()))
        global(var, member->getMemberLoc());
      else if (const auto *field = llvm::dyn_cast<FieldDecl>(member->getMemberDecl())) {
        if (field->isMutable())
          error(member->getMemberLoc(), "condvar predicate accesses mutable field '",
                field->getName(), "'");
        if (field->getType()->isReferenceType())
          error(member->getMemberLoc(), "condvar predicate reads through reference member '",
                field->getName(), "'");
        if (member->isArrow() && !isThis(member->getBase()))
          error(member->getMemberLoc(), "condvar predicate reads through a pointer");
      }
      return walk(member->getBase(), current);
    }
    if (const auto *unary = llvm::dyn_cast<UnaryOperator>(stmt)) {
      if (unary->getOpcode() == UO_Deref && !isThis(unary->getSubExpr()))
        error(loc, "condvar predicate reads through a pointer");
      if (unary->isIncrementDecrementOp() && !isOwn(unary->getSubExpr(), current))
        error(loc, "condvar predicate writes outside its own locals");
    }
    if (const auto *element = llvm::dyn_cast<ArraySubscriptExpr>(stmt))
      if (!element->getBase()->IgnoreParenImpCasts()->getType()->isArrayType())
        error(loc, "condvar predicate reads through a pointer");
    if (const auto *binary = llvm::dyn_cast<BinaryOperator>(stmt)) {
      if (binary->isPtrMemOp()) error(loc, "condvar predicate reads through a pointer");
      if (binary->isAssignmentOp() && !isOwn(binary->getLHS(), current))
        error(loc, "condvar predicate writes outside its own locals");
    }
    if (const auto *expr = llvm::dyn_cast<CallExpr>(stmt)) return call(expr, current);
    if (const auto *expr = llvm::dyn_cast<CXXConstructExpr>(stmt)) return construct(expr, current);
    if (const auto *bind = llvm::dyn_cast<CXXBindTemporaryExpr>(stmt))
      destroy(bind->getType(), bind->getExprLoc());
    if (const auto *def = llvm::dyn_cast<CXXDefaultArgExpr>(stmt))
      return walk(def->getExpr(), current);
    if (const auto *def = llvm::dyn_cast<CXXDefaultInitExpr>(stmt))
      return walk(def->getExpr(), current);
    walk(arrayFiller(stmt), current);
    for (const auto *child : stmt->children())
      walk(child, current);
  }
};

// Finds every use of a checked entry in the translation unit.
class Finder : public RecursiveASTVisitor<Finder> {
  using Base = RecursiveASTVisitor<Finder>;

public:
  explicit Finder(ASTContext &context) : ctx(context) {}

  bool shouldVisitTemplateInstantiations() const {
    return true;
  }

  bool TraverseDecl(Decl *decl) {
    const auto *function = llvm::dyn_cast_or_null<FunctionDecl>(decl);
    if (!function) return Base::TraverseDecl(decl);
    if (!traversed.insert(function)) return true;
    llvm::SaveAndRestore<const FunctionDecl *> frame(enclosing, function);
    return Base::TraverseDecl(decl);
  }

  // Unevaluated operands submit nothing.
  bool TraverseDecltypeType(DecltypeType *) {
    return true;
  }
  bool TraverseDecltypeTypeLoc(DecltypeTypeLoc) {
    return true;
  }
  bool TraverseCXXNoexceptExpr(CXXNoexceptExpr *) {
    return true;
  }
  bool TraverseUnaryExprOrTypeTraitExpr(UnaryExprOrTypeTraitExpr *) {
    return true;
  }

  bool VisitCallExpr(CallExpr *call) {
    const auto *target = call->getDirectCallee();
    const auto  kind   = entryKind(target);
    if (kind == Entry::None) return true;
    directUses.insert(call->getCallee()->IgnoreParenImpCasts());
    if (forwarding()) return true;
    if (kind == Entry::HttpDispatch && !genuine(target)) {
      reject(call->getExprLoc(), "cannot verify a look-alike HTTP dispatch entry");
      return true;
    }
    // Each instantiation has its own call expression, even when two of them
    // name the same specialization of the entry.
    if (!checked.insert(call)) return true;
    // A member operator call passes its object as the first argument.
    unsigned first = llvm::isa<CXXOperatorCallExpr>(call) && llvm::isa<CXXMethodDecl>(target);
    if (kind == Entry::Placed) ++first;
    llvm::ArrayRef<const Expr *> arguments(call->getArgs(), call->getNumArgs());
    arguments = arguments.drop_front(std::min<size_t>(first, arguments.size()));

    if (kind == Entry::Predicate) {
      ++predicateCount;
      Predicate predicate(ctx, call->getExprLoc());
      if (arguments.size() == 1)
        predicate.check(arguments.front());
      else
        reject(call->getExprLoc(), "cannot verify this condvar signature");
      return true;
    }
    ++submissionCount;
    Submission submission(ctx, call->getExprLoc(), kind == Entry::HttpDispatch);
    if (kind == Entry::HttpDispatch) {
      submission.httpDispatch(arguments);
      return true;
    }
    submission.task(arguments,
                    (runtimeEntry(plainName(target)) || kind == Entry::Placed) && genuine(target));
    return true;
  }

  bool VisitDeclRefExpr(DeclRefExpr *ref) {
    indirect(ref, llvm::dyn_cast<FunctionDecl>(ref->getDecl()), ref->getLocation());
    return true;
  }

  bool VisitMemberExpr(MemberExpr *member) {
    indirect(member, llvm::dyn_cast<FunctionDecl>(member->getMemberDecl()), member->getMemberLoc());
    return true;
  }

private:
  ASTContext                       &ctx;
  xpp::HashSet<const Expr *>         directUses;
  xpp::HashSet<const CallExpr *>     checked;
  xpp::HashSet<const FunctionDecl *> traversed;
  const FunctionDecl                *enclosing = nullptr;

  bool forwarding() const {
    return enclosing && isForwarder(enclosing);
  }

  void reject(SourceLocation loc, llvm::StringRef message) {
    auto &diag = ctx.getDiagnostics();
    diag.Report(loc, diag.getDiagnosticIDs()->getCustomDiagID(DiagnosticIDs::Error, "%0"))
      << message;
  }

  void indirect(const Expr *expr, const FunctionDecl *target, SourceLocation loc) {
    const auto kind = entryKind(target);
    if (kind == Entry::None || directUses.contains(expr) || forwarding()) return;
    reject(loc, kind == Entry::Predicate ? "cannot verify an indirect use of condvar"
                                         : "cannot verify an indirect use of a migratable entry");
  }
};

class Consumer : public ASTConsumer {
  xpp::Vec<FunctionDecl *> instantiated;

  // Also reports instantiations that the AST walk does not reach, such as
  // those of generic lambdas.
  bool HandleTopLevelDecl(DeclGroupRef group) override {
    for (auto *decl : group)
      if (auto *function = llvm::dyn_cast<FunctionDecl>(decl))
        if (function->isTemplateInstantiation()) instantiated.push(function);
    return true;
  }

  void HandleTranslationUnit(ASTContext &ctx) override {
    // An AST with compile errors is incomplete; the errors already fail the run.
    if (ctx.getDiagnostics().hasErrorOccurred()) return;
    Finder finder(ctx);
    finder.TraverseDecl(ctx.getTranslationUnitDecl());
    for (auto *function : instantiated)
      finder.TraverseDecl(function);
  }
};

class Action : public ASTFrontendAction {
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &, llvm::StringRef) override {
    return std::make_unique<Consumer>();
  }
};

class OneCommand : public tooling::CompilationDatabase {
public:
  explicit OneCommand(const tooling::CompileCommand &command) : command(command) {}
  std::vector<tooling::CompileCommand> getCompileCommands(llvm::StringRef) const override {
    return {command};
  }

private:
  const tooling::CompileCommand &command;
};

bool isCxxSource(llvm::StringRef path) {
  auto extension = llvm::sys::path::extension(path);
  if (!extension.consume_front(".")) return false;
  const auto type = driver::types::lookupTypeForExtension(extension);
  return driver::types::isCXX(type) && !driver::types::onlyPrecompileType(type);
}

// CMake can override the language of a source, including files whose names
// have no C++ suffix. The driver then receives an explicit -x option.
bool selectsCxx(const tooling::CompileCommand &command) {
  const auto &args = command.CommandLine;
  for (size_t i = 1; i < args.size(); ++i) {
    llvm::StringRef arg = args[i];
    if (!arg.consume_front("-x")) continue;
    if (arg.empty() && i + 1 < args.size()) arg = args[++i];
    return arg == "c++" || arg == "objective-c++" || arg == "c++-module";
  }
  return false;
}

// A precompiled header is built with the target but is not one of its sources.
bool isHeaderCommand(const tooling::CompileCommand &command) {
  const auto &args = command.CommandLine;
  for (size_t i = 1; i < args.size(); ++i) {
    llvm::StringRef arg = args[i];
    if (!arg.consume_front("-x")) continue;
    if (arg.empty() && i + 1 < args.size()) arg = args[++i];
    return arg.ends_with("-header");
  }
  return false;
}

bool matchesOutput(const tooling::CompileCommand &command) {
  if (outputFilter.empty()) return true;
  if (!command.Output.empty()) return llvm::StringRef(command.Output).contains(outputFilter);
  const auto &args = command.CommandLine;
  for (size_t i = 1; i + 1 < args.size(); ++i)
    if (args[i] == "-o") return llvm::StringRef(args[i + 1]).contains(outputFilter);
  return false;
}

// CompilationDatabase returns temporary command lists. Keep each argument's
// length and bytes together so even empty arguments retain their boundaries.
xpp::Vec<char> commandKey(const tooling::CommandLineArguments &args) {
  size_t size = args.size() * sizeof(size_t);
  for (const auto &arg : args)
    size += arg.size();
  xpp::Vec<char> key(size);
  for (const auto &arg : args) {
    const size_t length = arg.size();
    key.extend_from_slice({reinterpret_cast<const char *>(&length), sizeof(length)});
    key.extend_from_slice({arg.data(), length});
  }
  return key;
}

tooling::CommandLineArguments toolchain(const tooling::CommandLineArguments &args,
                                        llvm::StringRef) {
  // The adjuster returns Clang's argv type. Write the prefix directly into it.
  constexpr size_t kMaxAddedArgs = 7; // -w, resource dir, sysroot pair and libc++ triple
  tooling::CommandLineArguments result;
  result.reserve(args.size() + extraArgs.size() + kMaxAddedArgs);
  auto remaining = args.begin();
  if (remaining != args.end()) result.push_back(*remaining++);
  result.emplace_back("-w");
  if (!noToolchainArgs) {
    result.emplace_back("-resource-dir=" XPP_CHECK_RESOURCE_DIR);
#ifdef __APPLE__
    bool sysroot = false, stdlib = false;
    for (const auto &argument : args) {
      llvm::StringRef arg(argument);
      sysroot |= arg.starts_with("-isysroot") || arg.starts_with("--sysroot");
      stdlib |= arg == "-nostdinc++" || arg.starts_with("-stdlib=");
    }
    if (!sysroot) result.insert(result.end(), {"-isysroot", XPP_CHECK_SYSROOT});
    if (!stdlib) result.insert(result.end(), {"-nostdinc++", "-isystem", XPP_CHECK_LIBCXX});
#endif
  }
  result.insert(result.end(), extraArgs.begin(), extraArgs.end());
  result.insert(result.end(), remaining, args.end());
  return result;
}
} // namespace

int main(int argc, const char **argv) {
  cl::HideUnrelatedOptions(category);
  cl::ParseCommandLineOptions(argc, argv, "Checks migratable xpp task submissions\n");

  llvm::SmallString<256> databasePath(buildPath);
  llvm::sys::path::append(databasePath, "compile_commands.json");
  std::string error;
  auto        json = tooling::JSONCompilationDatabase::loadFromFile(
    databasePath, error, tooling::JSONCommandLineSyntax::AutoDetect);
  if (!json) {
    llvm::errs() << "xpp-check: error: " << error << "\n";
    return 2;
  }
  // No interpolation: a file without its own command is an error, not a guess.
  auto database = tooling::expandResponseFiles(std::move(json), llvm::vfs::getRealFileSystem());

  if (xppInclude.empty()) {
    llvm::errs() << "xpp-check: error: specify the SDK include directory with --xpp-include\n";
    return 2;
  }
  if (!llvm::sys::fs::is_directory(xppDirectory())) {
    llvm::errs() << "xpp-check: error: no xpp headers under " << xppInclude << "\n";
    return 2;
  }

  unsigned                               files  = 0;
  bool                                   failed = false;
  xpp::TreeSet<xpp::Vec<char>, ByteLess> checkedCommands;
  auto run = [&](const tooling::CompileCommand &command, const std::string &file) {
    OneCommand         one(command);
    tooling::ClangTool tool(one, file);
    tool.appendArgumentsAdjuster(toolchain);
    failed |= tool.run(tooling::newFrontendActionFactory<Action>().get()) != 0;
  };
  for (const auto &source : sources) {
    const bool             cxx = isCxxSource(source);
    llvm::SmallString<256> path(source);
    llvm::sys::fs::make_absolute(path);
    llvm::sys::path::remove_dots(path, true);
    // ClangTool takes an ArrayRef<std::string>. Reuse the path for all variants.
    const std::string file(path);
    unsigned          used = 0;
    for (const auto &command : database->getCompileCommands(path)) {
      if (!matchesOutput(command) || (!cxx && !selectsCxx(command))) continue;
      ++used;
      if (!outputFilter.empty()) checkedCommands.insert(commandKey(command.CommandLine));
      run(command, file);
    }
    if (!used) {
      if (!cxx) continue;
      llvm::errs() << "xpp-check: error: no compile command for " << path << "\n";
      return 2;
    }
    ++files;
  }
  // A target also compiles sources that are not in its SOURCES property, such
  // as INTERFACE_SOURCES of the libraries it links.
  if (!outputFilter.empty()) {
    for (const auto &command : database->getAllCompileCommands()) {
      if (!matchesOutput(command) || isHeaderCommand(command) ||
          (!isCxxSource(command.Filename) && !selectsCxx(command)) ||
          checkedCommands.contains(commandKey(command.CommandLine)))
        continue;
      run(command, command.Filename);
      ++files;
    }
  }
  if (!files) {
    llvm::errs() << "xpp-check: error: no C++ source to check\n";
    return 2;
  }
  if (failed) return 1;
  if (!submissionCount && !predicateCount && !allowNoEntries) {
    llvm::errs() << "xpp-check: error: no migratable submission found; check the entry "
                    "annotation or --entry, or pass --allow-no-entries\n";
    return 1;
  }
  llvm::outs() << "xpp-check: " << submissionCount << " submission(s), " << predicateCount
               << " condvar predicate(s) in " << files << " file(s) passed\n";
  return 0;
}
