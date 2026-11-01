#include "ofxMadOscQuery.h"
#include "OscQueryWebSocketClient.h"

#include <unordered_map>
#include <unordered_set>

namespace {
	const ofJson* resolveNodeByFullPath(const ofJson& root, std::string path) {
		if (path.empty()) return nullptr;
		if (path.front() == '/') path.erase(path.begin());
		const ofJson* node = &root;
		for (const auto& token : ofSplitString(path, "/", true, true)) {
			auto contentsIt = node->find("CONTENTS");
			if (contentsIt == node->end() || !contentsIt->is_object()) return nullptr;
			auto childIt = contentsIt->find(token);
			if (childIt == contentsIt->end()) return nullptr;
			node = &(*childIt);
		}
		return node;
	}

	const ofJson* findNodeByExactFullPath(const ofJson& node, const std::string& targetPath) {
		auto fullPathIt = node.find("FULL_PATH");
		if (fullPathIt != node.end() && fullPathIt->is_string() && fullPathIt->get<std::string>() == targetPath) {
			return &node;
		}

		auto contentsIt = node.find("CONTENTS");
		if (contentsIt == node.end() || !contentsIt->is_object()) return nullptr;
		for (auto it = contentsIt->begin(); it != contentsIt->end(); ++it) {
			if (const ofJson* found = findNodeByExactFullPath(it.value(), targetPath)) {
				return found;
			}
		}
		return nullptr;
	}

	std::string normalizeLookup(std::string value) {
		std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
			if (c == ' ' || c == '-') return '_';
			return static_cast<char>(std::tolower(c));
		});
		return value;
	}

	bool isMediaRootNode(const ofJson& node) {
		auto fullPathIt = node.find("FULL_PATH");
		if (fullPathIt == node.end() || !fullPathIt->is_string()) return false;
		const std::string fullPath = fullPathIt->get<std::string>();
		if (fullPath.rfind("/media/", 0) != 0) return false;
		if (fullPath.find('/', std::string("/media/").size()) != std::string::npos) return false;
		auto contentsIt = node.find("CONTENTS");
		return contentsIt != node.end() && contentsIt->is_object();
	}

	bool lookupMatches(const std::string& lhs, const std::string& rhs) {
		if (lhs.empty() || rhs.empty()) return false;
		if (lhs == rhs) return true;
		return lhs.find(rhs) != std::string::npos || rhs.find(lhs) != std::string::npos;
	}

	void collectStringLeaves(const ofJson& node, std::unordered_set<std::string>& outValues) {
		if (node.is_string()) {
			outValues.insert(normalizeLookup(node.get<std::string>()));
			return;
		}
		if (node.is_array()) {
			for (const auto& entry : node) collectStringLeaves(entry, outValues);
			return;
		}
		if (node.is_object()) {
			for (auto it = node.begin(); it != node.end(); ++it) collectStringLeaves(it.value(), outValues);
		}
	}

	std::unordered_set<std::string> normalizedSkipSet(const ofJson* skipKeys) {
		std::unordered_set<std::string> normalized;
		if (!skipKeys || !skipKeys->is_array()) return normalized;
		for (const auto& skipKey : *skipKeys) {
			if (skipKey.is_string()) {
				normalized.insert(normalizeLookup(skipKey.get<std::string>()));
			}
		}
		return normalized;
	}

	// Natural, case-insensitive order: "2_x" < "10_x", "Slt_spl" < "Slt_super".
	bool naturalLess(const std::string& a, const std::string& b) {
		size_t i = 0, j = 0;
		while (i < a.size() && j < b.size()) {
			const bool da = std::isdigit(static_cast<unsigned char>(a[i]));
			const bool db = std::isdigit(static_cast<unsigned char>(b[j]));
			if (da && db) {
				size_t ie = i, je = j;
				while (ie < a.size() && std::isdigit(static_cast<unsigned char>(a[ie]))) ie++;
				while (je < b.size() && std::isdigit(static_cast<unsigned char>(b[je]))) je++;
				// Compare digit runs by value: strip leading zeros, then length, then digits.
				size_t is = i, js = j;
				while (is + 1 < ie && a[is] == '0') is++;
				while (js + 1 < je && b[js] == '0') js++;
				if (ie - is != je - js) return ie - is < je - js;
				const int c = a.compare(is, ie - is, b, js, je - js);
				if (c != 0) return c < 0;
				i = ie;
				j = je;
			} else {
				const int ca = std::tolower(static_cast<unsigned char>(a[i]));
				const int cb = std::tolower(static_cast<unsigned char>(b[j]));
				if (ca != cb) return ca < cb;
				i++;
				j++;
			}
		}
		if ((a.size() - i) != (b.size() - j)) return (a.size() - i) < (b.size() - j);
		return a < b; // only case differs: keep a stable, deterministic order
	}

	// Children of an OSCQuery node in display order: parameters before
	// containers (a group's own opacity before its members'), each natural-sorted.
	std::vector<std::pair<std::string, const ofJson*>> orderedChildren(const ofJson& contents) {
		std::vector<std::pair<std::string, const ofJson*>> children;
		for (auto it = contents.begin(); it != contents.end(); ++it) children.emplace_back(it.key(), &it.value());
		auto isContainer = [](const ofJson* n) {
			auto c = n->find("CONTENTS");
			return c != n->end() && c->is_object();
		};
		std::stable_sort(children.begin(), children.end(), [&](const auto& x, const auto& y) {
			const bool cx = isContainer(x.second), cy = isContainer(y.second);
			if (cx != cy) return !cx;
			return naturalLess(x.first, y.first);
		});
		return children;
	}

	// Final page order: pinned parameters at their slot (1 = first, -1 = last,
	// -2 = second to last), everything else fills the free positions in filter
	// order. No gaps: a slot beyond the page length lands at the end. A taken
	// slot moves the later pin one step inward.
	std::vector<MadParameter *> arrangeSlots(const std::vector<MadParameter *> & generic,
	                                         const std::vector<std::pair<int, MadParameter *>> & pinned) {
		const int n = static_cast<int>(generic.size() + pinned.size());
		std::vector<MadParameter *> out(n, nullptr);
		auto place = [&](int idx, int step, MadParameter * parameter) {
			for (int i = idx; i >= 0 && i < n; i += step)
				if (!out[i]) { out[i] = parameter; return; }
			for (int i = idx; i >= 0 && i < n; i -= step)
				if (!out[i]) { out[i] = parameter; return; }
		};
		for (const auto & [slot, parameter] : pinned) {
			if (slot > 0) place(std::min(slot, n) - 1, +1, parameter);
			else place(std::max(n + slot, 0), -1, parameter);
		}
		size_t g = 0;
		for (auto & cell : out)
			if (!cell && g < generic.size()) cell = generic[g++];
		return out;
	}

	// A key segment like "F*" or "*_fs" (but not a bare "*") globs within one path segment.
	bool isPartialWildcard(const std::string& segment) {
		return segment != "*" && segment.find('*') != std::string::npos;
	}

	// '*' matches any run of characters inside a single segment; everything else is literal.
	bool segmentGlobMatches(const std::string& pattern, const std::string& text) {
		size_t p = 0, t = 0, star = std::string::npos, mark = 0;
		while (t < text.size()) {
			if (p < pattern.size() && pattern[p] == '*') {
				star = p++;
				mark = t;
			} else if (p < pattern.size() && pattern[p] == text[t]) {
				p++;
				t++;
			} else if (star != std::string::npos) {
				p = star + 1;
				t = ++mark;
			} else {
				return false;
			}
		}
		while (p < pattern.size() && pattern[p] == '*') p++;
		return p == pattern.size();
	}

	// A surface group is a /surfaces/ node with its own opacity but no output (mapping) section.
	bool isSurfaceGroupNode(const ofJson& node) {
		auto fullPathIt = node.find("FULL_PATH");
		if (fullPathIt == node.end() || !fullPathIt->is_string()) return false;
		if (fullPathIt->get<std::string>().rfind("/surfaces/", 0) != 0) return false;
		auto contentsIt = node.find("CONTENTS");
		if (contentsIt == node.end() || !contentsIt->is_object()) return false;
		return contentsIt->contains("opacity") && !contentsIt->contains("output");
	}

	bool isBindableNumericType(const ofJson& node) {
		auto itType = node.find("TYPE");
		if (itType == node.end() || !itType->is_string()) return false;
		const std::string type = itType->get<std::string>();
		return type == "f" || type == "d" || type == "i" || type == "h";
	}

	struct MediaCandidate {
		const ofJson* node = nullptr;
		std::string pageName;
	};

	std::string mediaPageNameFromNode(const std::string& fallbackName, const ofJson& mediaNode) {
		auto contentsIt = mediaNode.find("CONTENTS");
		if (contentsIt != mediaNode.end() && contentsIt->is_object()) {
			auto nameIt = contentsIt->find("name");
			if (nameIt != contentsIt->end() && nameIt->is_object()) {
				auto valueIt = nameIt->find("VALUE");
				if (valueIt != nameIt->end() && valueIt->is_array() && !valueIt->empty() && (*valueIt)[0].is_string()) {
					return (*valueIt)[0].get<std::string>();
				}
			}
		}
		return fallbackName;
	}

	MediaCandidate findMediaCandidateByNameHint(const ofJson& root, const std::string& mediaName) {
		MediaCandidate result;
		const std::string normalizedMediaName = normalizeLookup(mediaName);
		if (normalizedMediaName.empty()) return result;

		std::function<bool(const ofJson&, const std::string&)> visitMediaNode = [&](const ofJson& node, const std::string& fallbackKey) {
			if (isMediaRootNode(node)) {
				std::unordered_set<std::string> candidates;
				candidates.insert(normalizeLookup(fallbackKey));
				auto fullPathIt = node.find("FULL_PATH");
				if (fullPathIt != node.end() && fullPathIt->is_string()) {
					candidates.insert(normalizeLookup(fullPathIt->get<std::string>()));
				}
				auto descIt = node.find("DESCRIPTION");
				if (descIt != node.end() && descIt->is_string()) {
					candidates.insert(normalizeLookup(descIt->get<std::string>()));
				}
				collectStringLeaves(node, candidates);

				for (const auto& candidate : candidates) {
					if (!lookupMatches(candidate, normalizedMediaName)) continue;
					result.node = &node;
					result.pageName = mediaPageNameFromNode(fallbackKey, node);
					return true;
				}
			}

			auto contentsIt = node.find("CONTENTS");
			if (contentsIt == node.end() || !contentsIt->is_object()) return false;
			for (auto it = contentsIt->begin(); it != contentsIt->end(); ++it) {
				if (visitMediaNode(it.value(), it.key())) return true;
			}
			return false;
		};

		visitMediaNode(root, mediaName);
		return result;
	}

	bool populateMediaSubpageFromParameterMap(
		MadParameterPage& page,
		std::map<std::string, MadParameter>& parameterMap,
		const std::string& mediaName
	) {
		const std::string normalizedMediaName = normalizeLookup(mediaName);
		if (normalizedMediaName.empty()) return false;

		struct GroupMatch {
			int score = 0;
			std::vector<MadParameter*> parameters;
		};
		std::unordered_map<std::string, GroupMatch> groupedMatches;

		for (auto& entry : parameterMap) {
			const std::string& path = entry.second.getOscAddress();
			if (path.rfind("/media/", 0) != 0) continue;

			auto segments = ofSplitString(path, "/", true, true);
			if (segments.size() < 2) continue;
			const std::string groupKey = segments[1];
			const std::string normalizedGroupKey = normalizeLookup(groupKey);
			const std::string normalizedPath = normalizeLookup(path);
			const std::string normalizedParamName = normalizeLookup(entry.second.getName());

			int score = 0;
			if (lookupMatches(normalizedGroupKey, normalizedMediaName)) score += 120;
			if (lookupMatches(normalizedPath, normalizedMediaName)) score += 40;
			if (lookupMatches(normalizedParamName, normalizedMediaName)) score += 20;
			if (score == 0) continue;

			auto& group = groupedMatches[groupKey];
			group.score += score;
			group.parameters.push_back(&entry.second);
		}

		GroupMatch* bestMatch = nullptr;
		for (auto& groupedMatch : groupedMatches) {
			if (!bestMatch || groupedMatch.second.score > bestMatch->score ||
				(groupedMatch.second.score == bestMatch->score && groupedMatch.second.parameters.size() > bestMatch->parameters.size())) {
				bestMatch = &groupedMatch.second;
			}
		}

		if (!bestMatch) return false;
		for (auto* parameter : bestMatch->parameters) {
			page.addParameter(parameter);
		}
		return !page.isEmpty();
	}

	MediaCandidate findReferencedMediaCandidate(const ofJson& root, const ofJson& sourceNode) {
		MediaCandidate result;
		auto topIt = root.find("CONTENTS");
		if (topIt == root.end() || !topIt->is_object()) return result;
		auto mediaIt = topIt->find("media");
		if (mediaIt == topIt->end() || !mediaIt->is_object()) return result;
		auto mediaContentsIt = mediaIt->find("CONTENTS");
		if (mediaContentsIt == mediaIt->end() || !mediaContentsIt->is_object()) return result;

		std::unordered_set<std::string> sourceStrings;
		collectStringLeaves(sourceNode, sourceStrings);

		for (auto it = mediaContentsIt->begin(); it != mediaContentsIt->end(); ++it) {
			const auto& mediaNode = it.value();
			if (!mediaNode.is_object() || !isMediaRootNode(mediaNode)) continue;

			std::vector<std::string> candidates;
			candidates.push_back(normalizeLookup(it.key()));

			auto descIt = mediaNode.find("DESCRIPTION");
			if (descIt != mediaNode.end() && descIt->is_string()) {
				candidates.push_back(normalizeLookup(descIt->get<std::string>()));
			}

			std::string pageName = mediaPageNameFromNode(it.key(), mediaNode);
			candidates.push_back(normalizeLookup(pageName));

			for (const auto& candidate : candidates) {
				if (candidate.empty()) continue;
				if (sourceStrings.count(candidate) > 0) {
					result.node = &mediaNode;
					result.pageName = pageName;
					return result;
				}
			}
		}

		return result;
	}
}

ofxMadOscQuery::ofxMadOscQuery() { }
ofxMadOscQuery::~ofxMadOscQuery() {
	for (auto & parameter : parameterMap) {
		ofRemoveListener(parameter.second.oscSendEvent, this, &ofxMadOscQuery::oscSendToMadMapper);
	}
}

void ofxMadOscQuery::setup(string ip, int sendPort, int feedbackPort, int queryPort) {
	this->ip = ip;
	this->sendPort = sendPort;
	this->receivePort = feedbackPort;
	this->receiveAddress = "http://" + ip + ":" + ofToString(queryPort);
	oscSender.setup(ip, sendPort);
	oscReceiver.setup(feedbackPort);

	//    this->madMapperJson = receive(); // ofLoadJson("rawExample.json"); //
}

void ofxMadOscQuery::setup(string ip, int sendPort, int feedbackPort) {
	this->setup(ip, sendPort, feedbackPort, sendPort);
}
//--------------------------------------------------------------
ofJson ofxMadOscQuery::receive() {
	ofHttpResponse resp = ofLoadURL(receiveAddress);
	if (resp.data.size() == 0) {
		ofLogWarning("ofxMadOscQuery") << "MadMapper not open or OSCQuery endpoint unreachable: " << receiveAddress;
		return nullptr;
	}
	try {
		ofJson response;
		std::stringstream ssJSON;
		ssJSON << resp.data;
		ssJSON >> response;
		this->madMapperJson = response;
		return response;
	} catch (const std::exception& e) {
		ofLogError("ofxMadOscQuery") << "Failed to parse OSCQuery response from " << receiveAddress << ": " << e.what();
		return madMapperJson.is_null() ? ofJson(nullptr) : madMapperJson;
	}
}

void ofxMadOscQuery::updateValues() {
	this->madMapperJson = receive();
	for (auto & param : parameterMap) {
		string path = param.second.getOscAddress();
		vector<string> pathSeg = ofSplitString(path, "/");
		ofJson json = madMapperJson;
		for (int i = 1; i < (int)pathSeg.size(); i++) {
			json = json["CONTENTS"][pathSeg[i]];
		}
		if (!json.is_null()) {
			param.second.setFromRemoteRaw(json["VALUE"].at(0));
		}
	}
}
//--------------------------------------------------------------
// void ofxMadOscQuery::createParameterMap(ofJson json){
//
//
//
////    getParameterList(json["CONTENTS"]["surfaces"]["CONTENTS"], {"selected"});
//
////    getParameterList(json["CONTENTS"]["media"]["CONTENTS"], {"next", "per_type_selection", "previous", "select", "select_by_name", "selected"});
//
//    iterateContents(json["CONTENTS"]["surfaces"]);
//    cout << parameterMap.size() << endl;
//
//}

// void ofxMadOscQuery::iterateContents(ofJson json){
//     if(json["TYPE"]=="f") createParameter(json);
//     // dig deeper
//     for (nlohmann::json::iterator it = json.begin(); it != json.end(); ++it) {
//         if(it.key() == "CONTENTS"){
//             for (nlohmann::json::iterator it2 = it.value().begin(); it2 != it.value().end(); ++it2) {
//                 cout << it2.key() << endl;
//                 iterateContents(it2.value());
//             }
//             cout << "________________________" << endl;
//         }
//     }
// }

void ofxMadOscQuery::iterateFind(ofJson & jsonReturn, const ofJson & json, const string & key, const ofJson & jsonSkipKeys) {

	auto itFull = json.find("FULL_PATH");
	if (itFull == json.end() || !itFull->is_string()) return;
	string path = itFull->get<std::string>();
	vector<string> pathSeg = ofSplitString(path, "/");
	vector<string> keySeg = ofSplitString(key, "/");

	bool isKeyCompatible = true;
	for (size_t i = 0; i < keySeg.size() && i < pathSeg.size(); i++) {
		if (keySeg[i] == pathSeg[i]) {
		} else if (keySeg[i] == "*") {
			for (auto & skipKey : jsonSkipKeys) {
				if (skipKey.is_string() && pathSeg[i] == skipKey.get<std::string>()) {
					isKeyCompatible = false;
				}
			}
		} else {
			isKeyCompatible = false;
		}
	}

	if (isBindableNumericType(json) && isKeyCompatible) {
		jsonReturn = json;
		return;
	}

	for (auto it = json.begin(); it != json.end(); ++it) {
		if (it.key() == "CONTENTS") {
			for (auto it2 = it.value().begin(); it2 != it.value().end(); ++it2) {
				iterateFind(jsonReturn, it2.value(), key, jsonSkipKeys);
			}
		}
	}
}

void ofxMadOscQuery::iterateFind(const ofJson & json, const string & key, MadParameterPage * customPage, const ofJson & jsonSkipKeys) {
	std::vector<MadParameter *> found;
	iterateFind(json, key, found, jsonSkipKeys);
	for (auto * parameter : found) customPage->addParameter(parameter);
}

// Collects every bindable parameter matching `keyIn`, in display order.
void ofxMadOscQuery::iterateFind(const ofJson & json, const string & keyIn, std::vector<MadParameter *> & found, const ofJson & jsonSkipKeys) {
	// Older MadMapper versions exposed media under /medias/; saved pages still use it.
	std::string key = keyIn;
	if (key.rfind("/medias/", 0) == 0) {
		key = "/media/" + key.substr(std::string("/medias/").size());
	}
	const vector<string> keySeg = ofSplitString(key, "/");
	// Segments before the first '*' are literal: a subtree whose path leaves that
	// prefix can never match, so the walk skips it (a full walk per call made page
	// rebuilds take tens of seconds on large projects).
	size_t literalPrefix = 0;
	while (literalPrefix < keySeg.size() && keySeg[literalPrefix].find('*') == std::string::npos) literalPrefix++;

	auto pathMatches = [&](const std::string& path) {
		vector<string> pathSeg = ofSplitString(path, "/");

		bool isKeyCompatible = true;
		int j = 0;
		int i = 0;
		while (j < (int)keySeg.size() && i < (int)pathSeg.size()) {
			if (keySeg[j] == pathSeg[i]
			    || (isPartialWildcard(keySeg[j]) && segmentGlobMatches(keySeg[j], pathSeg[i]))) {
				j++;
				i++;
			} else if (keySeg[j] == "*") {
				for (auto & skipKey : jsonSkipKeys) {
					if (!skipKey.is_string()) continue;
					for (int n = j; n <= i && n < (int)pathSeg.size(); n++) {
						if (pathSeg[n] == skipKey.get<std::string>()) {
							isKeyCompatible = false;
						}
					}
				}

				if ((int)keySeg.size() - 1 != j && isPartialWildcard(keySeg[j + 1])) {
					// "*" followed by a glob segment: skip ahead to the first segment it matches.
					while (i < (int)pathSeg.size() && !segmentGlobMatches(keySeg[j + 1], pathSeg[i])) {
						i++;
					}
					if (i == j || i == (int)pathSeg.size()) isKeyCompatible = false;
				} else if ((int)keySeg.size() - 1 != j) {
					std::size_t foundPos = path.find("/" + keySeg[j + 1]);
					if (foundPos != std::string::npos) {
						int endPos = (int)foundPos + (int)keySeg[j + 1].size() + 1;
						if ((endPos == (int)path.size()) || path[endPos] == '/') {
							while (i < (int)pathSeg.size() && pathSeg[i] != keySeg[j + 1]) {
								i++;
							}
							if (i == j) isKeyCompatible = false;
						} else {
							isKeyCompatible = false;
						}
					}
				} else {
					if ((int)pathSeg.size() == (int)keySeg.size() && isKeyCompatible) {
						j = (int)keySeg.size();
					}
				}
				j++;
			} else {
				isKeyCompatible = false;
				break;
			}
		}
		return isKeyCompatible;
	};

	// depth = index of this node's segment in its split path ("" root = 0).
	std::function<void(const ofJson&, const std::string&, size_t)> walk;
	walk = [&](const ofJson& node, const std::string& fallbackPath, size_t depth) {
		std::string effectivePath = fallbackPath;
		auto itFull = node.find("FULL_PATH");
		if (itFull != node.end() && itFull->is_string()) {
			effectivePath = itFull->get<std::string>();
		}

		if (isBindableNumericType(node) && !effectivePath.empty() && pathMatches(effectivePath)) {
			if (MadParameter * parameter = createParameter(node)) found.push_back(parameter);
		}

		auto contentsIt = node.find("CONTENTS");
		if (contentsIt == node.end() || !contentsIt->is_object()) return;
		for (const auto& [childKey, child] : orderedChildren(*contentsIt)) {
			if (depth + 1 < literalPrefix && childKey != keySeg[depth + 1]) continue;
			const std::string childPath = effectivePath.empty() ? ("/" + childKey) : (effectivePath + "/" + childKey);
			walk(*child, childPath, depth + 1);
		}
	};

	walk(json, "", 0);
}

map<string, ofJson> ofxMadOscQuery::getContentMap(const ofJson & json, const string & key, const vector<string> & skipKeys) {
	map<string, ofJson> contentMap;
	vector<string> keySeg = ofSplitString(key, "/");
	if (keySeg.size() < 2) return contentMap;

	auto itTop = json.find("CONTENTS");
	if (itTop == json.end() || !itTop->is_object()) return contentMap;

	auto itCat = itTop->find(keySeg[1]);
	if (itCat == itTop->end() || !itCat->is_object()) return contentMap;

	auto itInner = itCat->find("CONTENTS");
	if (itInner == itCat->end() || !itInner->is_object()) return contentMap;

	const auto & container = *itInner;
	for (auto it = container.begin(); it != container.end(); ++it) {
		bool isKeyCompatible = true;
		if (keySeg.size() > 2 && keySeg[2] == "*") {
			for (auto & skipKey : skipKeys) {
				if (it.key() == skipKey) {
					isKeyCompatible = false;
				}
			}
		} else {
			isKeyCompatible = false;
		}

		if (isKeyCompatible) {
			contentMap[it.key()] = it.value();
		}
	}

	return contentMap;
}

void ofxMadOscQuery::getConnectedMediaName(string * mediaName, const ofJson & json, const string & key, const ofJson & jsonSkipKeys) {
	auto itFull = json.find("FULL_PATH");
	if (itFull == json.end() || !itFull->is_string()) return;
	string path = itFull->get<std::string>();
	vector<string> pathSeg = ofSplitString(path, "/");
	vector<string> keySeg = ofSplitString(key, "/");

	bool isKeyCompatible = true;
	int j = 0;
	int i = 0;
	while (j < (int)keySeg.size() && i < (int)pathSeg.size()) {
		if (keySeg[j] == pathSeg[i]) {
			j++;
			i++;
		} else if (keySeg[j] == "*") {
			if ((int)keySeg.size() - 1 != j) {
				std::size_t foundPos = path.find("/" + keySeg[j + 1]);
				if (foundPos != std::string::npos) {
					int endPos = (int)foundPos + (int)keySeg[j + 1].size() + 1;
					if ((endPos == (int)path.size()) || path[endPos] == '/') {
						while (i < (int)pathSeg.size() && pathSeg[i] != keySeg[j + 1]) {
							i++;
						}
					} else {
						isKeyCompatible = false;
					}
				}
			} else {
				if ((int)pathSeg.size() == (int)keySeg.size() && isKeyCompatible) {
					j = (int)keySeg.size();
				}
			}

			for (auto & skipKey : jsonSkipKeys) {
				if (!skipKey.is_string()) continue;
				for (int n = j; n < i; n++) {
					if (pathSeg[n] == skipKey.get<std::string>()) {
						isKeyCompatible = false;
					}
				}
			}
			j++;
		} else {
			isKeyCompatible = false;
			j++;
			i++;
		}
	}
	auto itType = json.find("TYPE");
	if (itType != json.end() && itType->is_string() && (*itType == "s") && isKeyCompatible) {
		auto itVal = json.find("VALUE");
		if (itVal != json.end() && itVal->is_array() && !itVal->empty() && (*itVal)[0].is_string()) {
			*mediaName = (*itVal)[0].get<std::string>();
		}
	}

	for (auto it = json.begin(); it != json.end(); ++it) {
		if (it.key() == "CONTENTS") {
			for (auto it2 = it.value().begin(); it2 != it.value().end(); ++it2) {
				getConnectedMediaName(mediaName, it2.value(), key, jsonSkipKeys);
			}
		}
	}
}

void ofxMadOscQuery::createCustomPages(ofxMidiDevice * midiDevice, const ofJson & jsonPages, const ofJson & madMapperJson, size_t serverId) {
	for (auto & page : jsonPages["pages"]) {
		// Only build pages belonging to this server
		size_t pageServerId = page.value("serverId", (size_t)0);
		if (pageServerId != serverId) continue;

		if (!page.contains("name") || !page["name"].is_string()) continue;
		std::string name = page["name"].get<std::string>();
		MadParameterPage customPage = MadParameterPage(name, midiDevice);
		// Resolve every filter first. A slot only applies to a filter that
		// resolves to exactly one parameter.
		struct ResolvedFilter {
			int slot = 0;
			std::vector<MadParameter *> found;
			bool pin() const { return slot != 0 && found.size() == 1; }
		};
		std::vector<ResolvedFilter> filters;
		const ofJson skipKeys = page.value("skipKeys", ofJson::array());
		for (auto & element : page["elements"]) {
			ResolvedFilter filter;
			std::string elementPath;
			if (element.is_string()) elementPath = element.get<std::string>();
			else if (element.is_object() && element.contains("path") && element["path"].is_string()) {
				elementPath = element["path"].get<std::string>();
				if (element.contains("slot") && element["slot"].is_number_integer()) filter.slot = element["slot"].get<int>();
			}
			else continue;
			iterateFind(madMapperJson, elementPath, filter.found, skipKeys);
			filters.push_back(std::move(filter));
		}

		// A pinned single parameter claims it wherever its filter is in the list;
		// wildcards skip claimed parameters. Otherwise the first filter wins.
		std::vector<MadParameter *> generic;
		std::vector<std::pair<int, MadParameter *>> pinned;
		std::unordered_set<std::string> onPage;
		for (const auto & filter : filters) {
			if (!filter.pin()) continue;
			MadParameter * parameter = filter.found.front();
			if (onPage.insert(parameter->getOscAddress()).second) pinned.emplace_back(filter.slot, parameter);
		}
		for (const auto & filter : filters) {
			if (filter.pin()) continue;
			for (auto * parameter : filter.found) {
				if (onPage.insert(parameter->getOscAddress()).second) generic.push_back(parameter);
			}
		}
		for (auto * parameter : arrangeSlots(generic, pinned)) customPage.addParameter(parameter);
		pages.push_back(customPage);
	}

	ofJson jsonSubpages = ofLoadJson("subpages.json");
	const ofJson* mediaSkipKeys = nullptr;
	const ofJson* mediaNestedSkipKeys = nullptr;
	static bool warnedMissingMediaSkipKeysInCustomPages = false;
	if (jsonSubpages.contains("media") && jsonSubpages["media"].contains("skipKeys") && jsonSubpages["media"]["skipKeys"].is_array()) {
		mediaSkipKeys = &jsonSubpages["media"]["skipKeys"];
	} else if (!warnedMissingMediaSkipKeysInCustomPages) {
		ofLogWarning("ofxMadOscQuery") << "subpages.json: missing or invalid media.skipKeys array; media filtering will not skip configured keys";
		warnedMissingMediaSkipKeysInCustomPages = true;
	}
	if (jsonSubpages.contains("media") && jsonSubpages["media"].contains("nestedSkipKeys") && jsonSubpages["media"]["nestedSkipKeys"].is_array()) {
		mediaNestedSkipKeys = &jsonSubpages["media"]["nestedSkipKeys"];
	}

	// Surface groups: make sure every member's opacity exists in parameterMap so the
	// loop below gives each member its normal subpages, and remember the membership
	// so the group's own opacity gets a page listing its members instead.
	std::map<std::string, std::vector<std::string>> groupMembers; // group opacity path -> member opacity paths
	{
		std::vector<std::string> pendingGroups;
		for (auto & param : parameterMap) {
			if (!param.second.isOpacityParameter) continue;
			const std::string& path = param.second.getOscAddress();
			const std::string parentPath = path.substr(0, path.find_last_of('/'));
			const ofJson* node = resolveNodeByFullPath(madMapperJson, parentPath);
			if (node && isSurfaceGroupNode(*node)) pendingGroups.push_back(parentPath);
		}
		while (!pendingGroups.empty()) {
			const std::string groupPath = pendingGroups.back();
			pendingGroups.pop_back();
			if (groupMembers.count(groupPath + "/opacity")) continue;
			auto& members = groupMembers[groupPath + "/opacity"];
			const ofJson* groupNode = resolveNodeByFullPath(madMapperJson, groupPath);
			if (!groupNode) continue;
			for (const auto& [childKey, childNode] : orderedChildren((*groupNode)["CONTENTS"])) {
				const ofJson& child = *childNode;
				auto childContents = child.find("CONTENTS");
				if (childContents == child.end() || !childContents->is_object()) continue;
				auto opacityIt = childContents->find("opacity");
				if (opacityIt == childContents->end()) continue;
				const std::string memberPath = groupPath + "/" + childKey + "/opacity";
				if (!parameterMap.count(memberPath) && !createParameter(*opacityIt)) continue;
				members.push_back(memberPath);
				if (isSurfaceGroupNode(child)) pendingGroups.push_back(groupPath + "/" + childKey);
			}
		}
	}

	bool hasRawExampleJson = false;
	ofJson rawExampleJson;
	if (ofFile::doesFileExist("rawExample.json")) {
		rawExampleJson = ofLoadJson("rawExample.json");
		hasRawExampleJson = !rawExampleJson.is_null();
	}

	for (auto & param : parameterMap) {
		if (param.second.isMaster) {
			std::string name = param.second.parentName;
			std::string parentPath = param.second.getOscAddress();
			auto slash = parentPath.find_last_of('/');
			if (slash != std::string::npos) parentPath = parentPath.substr(0, slash);

			auto groupIt = groupMembers.find(param.first);
			if (groupIt != groupMembers.end()) {
				// Group: its opacity stays a normal fader; select/media open the member list.
				MadParameterPage groupPage = MadParameterPage(name, midiDevice, 13, true, true);
				for (const auto& memberPath : groupIt->second) {
					groupPage.addParameter(&parameterMap[memberPath]);
				}
				param.second.setIsGroup(true);
				param.second.setConnectedMediaName(name);
				subPages.push_back(groupPage);
				continue;
			}

			MadParameterPage customSubpage = MadParameterPage(name, midiDevice, 13, true);
			const std::string section = param.second.isFixtureParameter ? "luminosity" : "opacity";
			if (jsonSubpages.contains(section)) {
				for (auto & element : jsonSubpages[section]["elements"]) {
					if (!element.is_string()) continue;
					// Anchor on the surface's own path: exact (no bleed between same-named
					// surfaces in different groups) and lets iterateFind prune the walk.
					string newKey = parentPath + element.get<std::string>();
					iterateFind(madMapperJson, newKey, &customSubpage, jsonSubpages[section]["skipKeys"]);
				}
			}
			subPages.push_back(customSubpage);

			string mediaName;
			if (const ofJson* visualName = resolveNodeByFullPath(madMapperJson, parentPath + "/visual/name")) {
				auto valueIt = visualName->find("VALUE");
				if (valueIt != visualName->end() && valueIt->is_array() && !valueIt->empty() && (*valueIt)[0].is_string()) {
					mediaName = (*valueIt)[0].get<std::string>();
				}
			}

			if (mediaName.empty()) {
				if (const ofJson* sourceNode = resolveNodeByFullPath(madMapperJson, parentPath)) {
					auto mediaCandidate = findReferencedMediaCandidate(madMapperJson, *sourceNode);
					if (mediaCandidate.node && !mediaCandidate.pageName.empty()) {
						mediaName = mediaCandidate.pageName;
					}
					if (mediaName.empty() && mediaCandidate.node) {
						mediaName = mediaPageNameFromNode(name, *mediaCandidate.node);
					}
				}
			}

			if (mediaName.empty() && hasRawExampleJson) {
				if (const ofJson* sourceNode = resolveNodeByFullPath(rawExampleJson, parentPath)) {
					auto mediaCandidate = findReferencedMediaCandidate(rawExampleJson, *sourceNode);
					if (mediaCandidate.node && !mediaCandidate.pageName.empty()) {
						mediaName = mediaCandidate.pageName;
					}
					if (mediaName.empty() && mediaCandidate.node) {
						mediaName = mediaPageNameFromNode(name, *mediaCandidate.node);
					}
				}
			}

			if (!mediaName.empty() && mediaName != "4x4.png") {
				const ofJson* mediaNode = nullptr;
				std::string mediaPageName = mediaName;
				bool mediaPageBuiltFromParameters = false;
				bool mediaNodeFromRawExample = false;
				std::vector<std::string> mediaNameVariants;
				mediaNameVariants.push_back(mediaName);
				std::string normalizedMediaName = mediaName;
				ofStringReplace(normalizedMediaName, " ", "_");
				if (normalizedMediaName != mediaName) mediaNameVariants.push_back(normalizedMediaName);

				for (const auto& mediaNameVariant : mediaNameVariants) {
					mediaNode = resolveNodeByFullPath(madMapperJson, "/media/" + mediaNameVariant);
					if (!mediaNode) mediaNode = findNodeByExactFullPath(madMapperJson, "/media/" + mediaNameVariant);
					if (mediaNode && !isMediaRootNode(*mediaNode)) mediaNode = nullptr;
					if (!mediaNode) continue;
					mediaPageName = mediaPageNameFromNode(mediaPageName, *mediaNode);
					break;
				}

				if (!mediaNode) {
					auto mediaCandidate = findMediaCandidateByNameHint(madMapperJson, mediaName);
					if (mediaCandidate.node) {
						mediaNode = mediaCandidate.node;
						if (!mediaCandidate.pageName.empty()) mediaPageName = mediaCandidate.pageName;
					}
				}

				if (!mediaNode) {
					if (const ofJson* sourceNode = resolveNodeByFullPath(madMapperJson, parentPath)) {
						auto mediaCandidate = findReferencedMediaCandidate(madMapperJson, *sourceNode);
						if (mediaCandidate.node) {
							mediaNode = mediaCandidate.node;
							if (!mediaCandidate.pageName.empty()) mediaPageName = mediaCandidate.pageName;
						}
					}
				}

				if (!mediaNode && hasRawExampleJson) {
					for (const auto& mediaNameVariant : mediaNameVariants) {
						mediaNode = resolveNodeByFullPath(rawExampleJson, "/media/" + mediaNameVariant);
						if (!mediaNode) mediaNode = findNodeByExactFullPath(rawExampleJson, "/media/" + mediaNameVariant);
						if (mediaNode && !isMediaRootNode(*mediaNode)) mediaNode = nullptr;
						if (!mediaNode) continue;
						mediaPageName = mediaPageNameFromNode(mediaPageName, *mediaNode);
						mediaNodeFromRawExample = true;
						break;
					}

					if (!mediaNode) {
						auto mediaCandidate = findMediaCandidateByNameHint(rawExampleJson, mediaName);
						if (mediaCandidate.node) {
							mediaNode = mediaCandidate.node;
							if (!mediaCandidate.pageName.empty()) mediaPageName = mediaCandidate.pageName;
							mediaNodeFromRawExample = true;
						}
					}
				}

				MadParameterPage customMediaSubpage = MadParameterPage(mediaPageName, midiDevice, 13, true);
				if (mediaNode) {
					auto chosenPathIt = mediaNode->find("FULL_PATH");
					if (chosenPathIt != mediaNode->end() && chosenPathIt->is_string()) {
						ofLogNotice("ofxMadOscQuery") << "Media node selected for '" << mediaName
							<< "': " << chosenPathIt->get<std::string>();
					}
					setupPageFromJson(subPages, customMediaSubpage, midiDevice, *mediaNode, "media", mediaSkipKeys, mediaNestedSkipKeys);
				} else {
					mediaPageBuiltFromParameters = populateMediaSubpageFromParameterMap(customMediaSubpage, parameterMap, mediaName);
				}

				if (!customMediaSubpage.isEmpty()) {
					ofLogNotice("ofxMadOscQuery") << "Created media subpage '" << mediaPageName
						<< "' with " << customMediaSubpage.getParameters()->size() << " parameters"
						<< " (from parameter map=" << mediaPageBuiltFromParameters
						<< ", rawExample=" << mediaNodeFromRawExample << ")";
					param.second.setConnectedMediaName(mediaPageName);
					subPages.push_back(customMediaSubpage);
				} else {
					ofLogNotice("ofxMadOscQuery") << "Media subpage for '" << mediaName << "' stayed empty"
						<< " (fallback media node found=" << (mediaNode != nullptr)
						<< ", parameter map fallback=" << mediaPageBuiltFromParameters
						<< ", rawExample=" << mediaNodeFromRawExample << ")";
				}
			}
		}
	}
}

void ofxMadOscQuery::createCustomPage(std::list<MadParameterPage> & pages, ofxMidiDevice * midiDevice, const ofJson & json) {
	if (!json.is_object() || !json.contains("pages") || !json["pages"].is_array()) return;
	for (const auto & page : json["pages"]) {
		if (!page.is_object()) continue;
		if (!page.contains("name") || !page["name"].is_string()) continue;
		std::string name = page["name"].get<std::string>();
		MadParameterPage customPage = MadParameterPage(name, midiDevice);
		for (const char* key : {"surfaces", "fixtures", "media", "modules"}) {
			if (!page.contains(key) || !page[key].is_array()) continue;
			for (const auto & element : page[key]) {
				addParameterToCustomPage(element, key, &customPage);
			}
		}
		pages.push_front(customPage);
	}
}

void ofxMadOscQuery::addParameterToCustomPage(const ofJson & element, const std::string & type, MadParameterPage * customPage) {
	std::string elementName;
	if (element.is_string())
		elementName = element.get<std::string>();
	else
		elementName = ofToString(element).substr(1, ofToString(element).size() - 2);
	std::string typeName = "/" + type + "/";

	for (auto & surfaceParam : parameterMap) {
		std::string paramName = ofToString(surfaceParam.first);
		if (elementName == "*") {
			if ((surfaceParam.first.rfind(typeName, 0) == 0) && !(surfaceParam.first.rfind(typeName + "selected", 0) == 0)) {
				(*customPage).addParameter(&surfaceParam.second);
			}
		} else if (elementName == paramName) {
			(*customPage).addParameter(&surfaceParam.second);
		} else if (matchesGroupWildcard(paramName, elementName)) {
			(*customPage).addParameter(&surfaceParam.second);
		} else {
			auto parsedName = elementName.substr(2, elementName.size() - 2);
			std::vector<std::string> seglist;
			std::stringstream ss(paramName);
			std::string segment;
			while (std::getline(ss, segment, '/')) {
				seglist.push_back(segment);
			}
			if (seglist.size() > 3 && seglist[3] == parsedName && seglist[2] != "selected") {
				(*customPage).addParameter(&surfaceParam.second);
			}
		}
	}
}

bool ofxMadOscQuery::matchesGroupWildcard(const std::string & paramNameIn, const std::string & elementName) {
	std::string paramName = paramNameIn;
	if (paramName.find("Group") == std::string::npos) {
		return false;
	}
	paramName = paramName.substr(1, ofToString(paramName).size());
	std::stringstream ss(paramName);
	std::string segment;
	std::vector<std::string> segList;
	while (std::getline(ss, segment, '/')) {
		segList.push_back(segment);
	}

	for (int i = (int)segList.size() - 1; i > 1; i--) {
		auto seg = segList[i];
		if (!seg.empty() && seg != "Group" && elementName.find(seg) != std::string::npos) {
			return true;
		}
	}
	return false;
}

void ofxMadOscQuery::createSubPages(std::list<MadParameterPage> & pages, ofxMidiDevice * midiDevice, const ofJson & json) {
	auto itTop = json.find("CONTENTS");
	if (itTop == json.end() || !itTop->is_object()) return;

	ofJson jsonSubpages = ofLoadJson("subpages.json");
	const ofJson* mediaSkipKeys = nullptr;
	static bool warnedMissingMediaSkipKeysInCreateSubPages = false;
	if (jsonSubpages.contains("media") && jsonSubpages["media"].contains("skipKeys") && jsonSubpages["media"]["skipKeys"].is_array()) {
		mediaSkipKeys = &jsonSubpages["media"]["skipKeys"];
	} else if (!warnedMissingMediaSkipKeysInCreateSubPages) {
		ofLogWarning("ofxMadOscQuery") << "subpages.json: missing or invalid media.skipKeys array; media filtering will not skip configured keys";
		warnedMissingMediaSkipKeysInCreateSubPages = true;
	}

	const std::initializer_list<std::string> keyTypes{ "surfaces", "laser_surfaces", "media", "fixtures" };
	for (auto & keyType : keyTypes) {
		auto itType = itTop->find(keyType);
		if (itType == itTop->end() || !itType->is_object()) continue;
		auto itCont = itType->find("CONTENTS");
		if (itCont == itType->end() || !itCont->is_object()) continue;

		for (auto it = itCont->begin(); it != itCont->end(); ++it) {
			const auto & element = it.value();
			auto itDesc = element.find("DESCRIPTION");
			if (itDesc == element.end() || !itDesc->is_string()) continue;

			auto skipDescriptions = { "Next", "Per Type Selection", "Previous", "Select", "Select By Name", "Selected", "selected", "children" };
			bool shouldSkip = false;
			for (auto & skipDescription : skipDescriptions) {
				if (*itDesc == skipDescription) {
					shouldSkip = true;
					break;
				}
			}
			if (shouldSkip) continue;

			const std::string currentKeyType = keyType;
			auto keyword = itDesc->get<std::string>();
			MadParameterPage page = MadParameterPage(keyword, midiDevice, true);
			const ofJson* pageSkipKeys = (currentKeyType == "media") ? mediaSkipKeys : nullptr;
			setupPageFromJson(pages, page, midiDevice, element, currentKeyType, pageSkipKeys);
			if (!page.isEmpty()) {
				pages.push_back(page);
			}
		}
	}
}

void ofxMadOscQuery::setupPageFromJson(std::list<MadParameterPage> & pages, MadParameterPage & page, ofxMidiDevice * midiDevice, const ofJson & element, const string & keyType, const ofJson * skipKeys, const ofJson * nestedSkipKeys) {
	auto itCont = element.find("CONTENTS");
	if (itCont == element.end() || !itCont->is_object()) return;
	const auto skipSet = normalizedSkipSet(skipKeys);
	// Below the root, nestedSkipKeys apply too (e.g. color-picker channels, Resolution
	// width/height) — at the root those names are real inputs such as ISF "hue".
	ofJson childSkipKeys = skipKeys ? *skipKeys : ofJson::array();
	if (nestedSkipKeys && nestedSkipKeys->is_array()) {
		for (const auto & key : *nestedSkipKeys) childSkipKeys.push_back(key);
	}

	for (auto it = itCont->begin(); it != itCont->end(); ++it) {
		const auto & contents = it.value();
		const std::string normalizedEntryKey = normalizeLookup(it.key());
		auto itDesc = contents.find("DESCRIPTION");
		std::string description;
		if (itDesc != contents.end() && itDesc->is_string()) {
			description = itDesc->get<std::string>();
		}
		const std::string normalizedDescription = normalizeLookup(description);

		auto skipDescriptions = { "Resolution", "Assign To Selected Surfaces", "Assign To All Surfaces", "Restart", "Select", "selected" };
		for (auto & skipDescription : skipDescriptions) {
			auto innerDesc = element["CONTENTS"].find("DESCRIPTION");
			if (innerDesc != element["CONTENTS"].end() && *innerDesc == skipDescription) {
				return;
			}
		}

		if (keyType == "media") {
			if (!skipSet.empty() && (skipSet.count(normalizedDescription) > 0 || skipSet.count(normalizedEntryKey) > 0)) {
				continue;
			}
			if (isBindableNumericType(contents)) {
				page.addParameter(createParameter(contents));
				continue;
			}
			if (contents.find("CONTENTS") != contents.end() && contents["CONTENTS"].is_object()) {
				setupPageFromJson(pages, page, midiDevice, contents, keyType, &childSkipKeys);
			}
			continue;
		}

		if (description.empty()) continue;

		if (description == "Opacity") {
			MadParameter * newOpacityParameter = createParameter(contents);
			page.addParameter(newOpacityParameter);
			if (!newOpacityParameter) return;
			bool bIsGroup = false;
			if (keyType == "surfaces" && element["CONTENTS"].find("output") == element["CONTENTS"].end()) {
				bIsGroup = true;
			} else if (keyType == "fixtures" && element["CONTENTS"].size() > 10) {
				bIsGroup = true;
			} else
				return;
			newOpacityParameter->setIsGroup(bIsGroup);
			auto groupNameIt = element.find("DESCRIPTION");
			std::string groupName = groupNameIt != element.end() && groupNameIt->is_string() ? groupNameIt->get<std::string>() : "Group";
			MadParameterPage subPage = MadParameterPage(groupName, midiDevice, true);
			auto subContIt = contents.find("CONTENTS");
			if (subContIt != contents.end() && subContIt->is_object()) {
				setupPageFromJson(pages, subPage, midiDevice, *subContIt, keyType, skipKeys);
			}
			string searchString = groupName + "/*/opacity";
			auto customJson = ofJson::parse("{ \"pages\": [{\"name\": \"" + groupName + "_SubPage\", \"surfaces\": [\"" + searchString + "\"]}]}");
			createCustomPage(pages, midiDevice, customJson);
		} else if (description == "Color") {
			auto colorCont = contents.find("CONTENTS");
			if (colorCont != contents.end() && colorCont->is_object()) {
				for (auto itColor = colorCont->begin(); itColor != colorCont->end(); ++itColor) {
					auto cdesc = itColor.value().find("DESCRIPTION");
					if (cdesc != itColor.value().end() && cdesc->is_string()) {
						auto s = cdesc->get<std::string>();
						if (s == "Red" || s == "Green" || s == "Blue") {
							page.addParameter(createParameter(itColor.value()));
						}
					}
				}
			}
		} else if (description == "fx") {
			auto fxCont = contents.find("CONTENTS");
			if (fxCont != contents.end() && fxCont->is_object()) {
				for (auto itFx = fxCont->begin(); itFx != fxCont->end(); ++itFx) {
					auto fdesc = itFx.value().find("DESCRIPTION");
					auto ftype = itFx.value().find("TYPE");
					if (fdesc != itFx.value().end() && ftype != itFx.value().end() && fdesc->is_string() && ftype->is_string() && *fdesc != "FX Type" && isBindableNumericType(itFx.value())) {
						page.addParameter(createParameter(itFx.value()));
					}
				}
			}
		}
	}
}

void ofxMadOscQuery::oscSendToMadMapper(ofxOscMessage & m) {
	oscSender.sendMessage(m, false);
}

void ofxMadOscQuery::oscReceiveMessages(ofParameterGroup & syncGroup) {
	while (oscReceiver.hasWaitingMessages()) {
		oscReceiver.getParameter(syncGroup);
	}
	//
	//    while(oscReceiver.hasWaitingMessages()){
	//        ofxOscMessage m;
	//        oscReceiver.getNextMessage(m);
	//        ofLog() << "Received message on adress: " << m.getAddress() << endl;
	//
	//        if(m.getAddress() == "/media/select_by_name"){
	//            lastSelectedMedia = m.getArgAsString(0);
	//            ofLog() << "Connected Media " << lastSelectedMedia << endl;
	//
	//            ofNotifyEvent(mediaNameE, lastSelectedMedia, this);
	//        }
	//    }
}

//--------------------------------------------------------------
MadParameter * ofxMadOscQuery::createParameter(ofJson parameterValues) {
	auto fpIt = parameterValues.find("FULL_PATH");
	if (fpIt == parameterValues.end() || !fpIt->is_string()) {
		ofLogError("ofxMadOscQuery") << "createParameter: FULL_PATH missing or not a string"
		                             << " (type=" << (fpIt == parameterValues.end() ? "missing" : fpIt->type_name()) << ")"
		                             << " — skipping node";
		return nullptr;
	}
	std::string key = fpIt->get<std::string>();
	parameterMap[key] = MadParameter(parameterValues);
	auto val = &parameterMap.operator[](key);
	ofAddListener(val->oscSendEvent, this, &ofxMadOscQuery::oscSendToMadMapper);
	return val;
}

// -------------------------------------------------------------- WebSocket support
bool ofxMadOscQuery::connectWebSocket(int port) {
	if (!wsClient) {
		wsClient = std::make_unique<OscQueryWebSocketClient>();
	}
	std::string host = ip.empty() ? "127.0.0.1" : ip;
	wsConnected = wsClient->connect(host, port, [this](const std::string & msg) { handleWebSocketMessage(msg); });
	// A (re)connect always yields a fresh socket with no server-side LISTEN
	// subscriptions, so the dedupe set must be reset either way — otherwise
	// subscribeAllParameters() after a reconnect silently subscribes nothing.
	subscribedPaths.clear();
	if (!wsConnected) {
		ofLogWarning("ofxMadOscQuery") << "WebSocket connect failed to " << host << ":" << port;
	} else {
		ofLogNotice("ofxMadOscQuery") << "WebSocket connected on port " << port;
	}
	return wsConnected;
}

void ofxMadOscQuery::disconnectWebSocket() {
	if (wsClient) wsClient->disconnect();
	wsConnected = false;
	subscribedPaths.clear();
}

bool ofxMadOscQuery::isWebSocketConnected() const { return wsConnected; }

void ofxMadOscQuery::subscribeParameter(const std::string & path) {
	if (!wsClient || !wsConnected) return;
	if (subscribedPaths.find(path) != subscribedPaths.end()) return;
	ofJson msg;
	msg["COMMAND"] = "LISTEN";
	msg["DATA"] = path;
	if (wsClient->sendText(msg.dump())) {
		subscribedPaths.insert(path);
	}
}

void ofxMadOscQuery::subscribeAllParameters() {
	if (!wsClient || !wsConnected) return;
	for (auto & kv : parameterMap) subscribeParameter(kv.first);
}

void ofxMadOscQuery::subscribePageParameters(const MadParameterPage & page) {
	if (!wsClient || !wsConnected) return;
	auto * params = page.getParameters();
	if (!params) return;
	for (auto * p : *params) {
		if (!p) continue;
		subscribeParameter(p->getOscAddress());
	}
}

void ofxMadOscQuery::unsubscribeAll() {
	if (wsClient && wsConnected) {
		ofJson msg;
		msg["COMMAND"] = "LISTEN";
		msg["DATA"] = ofJson::array();
		wsClient->sendText(msg.dump());
	}
	subscribedPaths.clear();
}

void ofxMadOscQuery::pullPageValues(const MadParameterPage & page) {
	madMapperJson = receive();
	auto * params = page.getParameters();
	if (!params) return;
	for (auto * p : *params) {
		if (!p) continue;
		const std::string path = p->getOscAddress();
		if (path.empty()) continue;
		vector<string> seg = ofSplitString(path, "/");
		ofJson json = madMapperJson;
		bool found = true;
		for (size_t i = 1; i < seg.size(); ++i) {
			auto it = json.find("CONTENTS");
			if (it == json.end()) { found = false; break; }
			json = (*it)[seg[i]];
			if (json.is_null()) { found = false; break; }
		}
		if (found && json.contains("VALUE") && json["VALUE"].is_array() && !json["VALUE"].empty()) {
			std::lock_guard<std::mutex> lock(paramMutex);
			p->setFromRemoteRaw(json["VALUE"].at(0));
		}
	}
}

void ofxMadOscQuery::handleWebSocketMessage(const std::string & msg) {
	ofJson json;
	try {
		json = ofJson::parse(msg);
	} catch (const std::exception & e) {
		ofLogWarning("ofxMadOscQuery") << "WS parse failed: " << e.what();
		return;
	}

	std::string path;
	if (json.contains("PATH") && json["PATH"].is_string()) path = json["PATH"].get<std::string>();
	else if (json.contains("path") && json["path"].is_string()) path = json["path"].get<std::string>();
	else if (json.contains("NAME") && json["NAME"].is_string()) path = json["NAME"].get<std::string>();
	else if (json.contains("name") && json["name"].is_string()) path = json["name"].get<std::string>();
	else if (json.contains("FULL_PATH") && json["FULL_PATH"].is_string()) path = json["FULL_PATH"].get<std::string>();
	else if (json.contains("full_path") && json["full_path"].is_string()) path = json["full_path"].get<std::string>();

	if (path.empty()) {
		ofLogWarning("ofxMadOscQuery") << "WS message missing PATH/NAME/FULL_PATH";
		return;
	}

	// Forward raw path updates so higher layers (e.g. cue timeline grid) can react
	// even when the path is not part of parameterMap.
	ofNotifyEvent(webSocketPathE, path, this);

	std::string lookupPath = path;
	if (!lookupPath.empty() && lookupPath.front() != '/') {
		lookupPath = "/" + lookupPath;
	}
	if (lookupPath.rfind("/medias/", 0) == 0) {
		lookupPath = "/media/" + lookupPath.substr(std::string("/medias/").size());
	}

	float value = 0.f;
	bool gotVal = false;
	std::function<bool(const ofJson&, float&)> extractNumeric;
	extractNumeric = [&](const ofJson& node, float& out) -> bool {
		if (node.is_number_float()) {
			out = node.get<float>();
			return true;
		}
		if (node.is_number_integer()) {
			out = static_cast<float>(node.get<int>());
			return true;
		}
		if (node.is_array() && !node.empty()) {
			const auto& first = node.at(0);
			if (first.is_number_float()) {
				out = first.get<float>();
				return true;
			}
			if (first.is_number_integer()) {
				out = static_cast<float>(first.get<int>());
				return true;
			}
			if (first.is_object()) {
				auto vIt = first.find("value");
				if (vIt != first.end()) return extractNumeric(*vIt, out);
				vIt = first.find("VALUE");
				if (vIt != first.end()) return extractNumeric(*vIt, out);
			}
		}
		if (node.is_object()) {
			auto vIt = node.find("value");
			if (vIt != node.end() && extractNumeric(*vIt, out)) return true;
			vIt = node.find("VALUE");
			if (vIt != node.end() && extractNumeric(*vIt, out)) return true;
		}
		return false;
	};

	if (json.contains("VALUE") && extractNumeric(json["VALUE"], value)) {
		gotVal = true;
	} else if (json.contains("value") && extractNumeric(json["value"], value)) {
		gotVal = true;
	} else if (json.contains("ARGS") && extractNumeric(json["ARGS"], value)) {
		gotVal = true;
	} else if (json.contains("args") && extractNumeric(json["args"], value)) {
		gotVal = true;
	}

	if (!gotVal) {
		ofLogWarning("ofxMadOscQuery") << "WS message missing VALUE/ARGS for " << lookupPath;
		return;
	}

	{
		std::lock_guard<std::mutex> lock(paramMutex);
		auto it = parameterMap.find(lookupPath);
		if (it == parameterMap.end()) return;
		float current = it->second.get();
		if (std::fabs(current - value) < 1e-6f) return; // avoid echo loop
		it->second.setFromRemoteRaw(value);
	}
}

