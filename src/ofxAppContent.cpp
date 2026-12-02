//
//  ofxAppContent.cpp
//
//  Created by Oriol Ferrer Mesià aug/2016
//
//

#include "ofxAppContent.h"
#include "ofxAppUtils.h"
#include "ofxApp.h"
#include "ofxChecksum.h"
#include "ofxAppErrorReporter.h"
#include "ofxGoogleAnalytics.h"
#include <algorithm>
#include <fstream>
#include <future>
#include <system_error>
#include <unordered_set>

void ofxAppContent::setup(	const std::string &  ID,
							const std::string &  jsonSrc,
						  	const std::string &  jsonSrc_offline,
						  	bool useOfflineJson,
							const std::string &  jsonDestinationDir_,
							int numThreads_,
						  	int maxDlRetries,
						  	int copyBufferSizeKb,
							int numConcurrentDownloads,
							int speedLimitKBs,
							int timeoutDownloads,
						  	int timeoutApiEndpoint,
							bool shouldSkipObjectTests,
							float idleTimeAfterEachDownload,
						    const std::pair<std::string,std::string> & downloaderCredentials,
						  	ofxChecksum::Type checksumType,
						  	const ofxSimpleHttp::ProxyConfig & downloaderProxyConfig,
							const std::pair<std::string,std::string> & apiEndPointCredentials,
							const ofxSimpleHttp::ProxyConfig & apiEndpointProxyConfig,
						  	const map<std::string, std::string> customHeaders,
							const ofxApp::ParseFunctions & contentCfg,
							const ofxAssets::DownloadPolicy assetDownloadPolicy,
						  	const ofxAssets::UsagePolicy assetUsagePolicy,
							const ofxAssets::ObjectUsagePolicy & objectUsagePolicy,
							const std::string & assetsLocationPath,
						  	bool skipChecksumTests,
						  	float assetErrorsScreenReportTimeSeconds){

	state = ContentState::IDLE;
	parsedObjects.clear();
	this->ID = ID;
	this->assetErrorsScreenReportTimeSeconds = assetErrorsScreenReportTimeSeconds;
	this->jsonURL = jsonSrc;
	this->jsonURL_offline = jsonSrc_offline;
	this->useOfflineJson = useOfflineJson;
	this->contentCfg = contentCfg;
	this->assetDownloadPolicy = assetDownloadPolicy;
	this->assetUsagePolicy = assetUsagePolicy;
	this->objectUsagePolicy = objectUsagePolicy;
	this->jsonDestinationDir = jsonDestinationDir_;
	setNumThreads(numThreads_);
	this->shouldSkipObjectTests = shouldSkipObjectTests;
	this->assetsLocationPath = assetsLocationPath;
	this->shouldSkipSha1Tests = skipChecksumTests;
	if(skipChecksumTests){
		ofLogWarning("ofxAppContent-" + ID) << "Running with skipChecksumTests == TRUE! Never run in this mode in production!";
	}

	//config the http downloader if you need to (proxy, etc)
	// Optional setting: existing applications keep connection reuse disabled.
	const std::string reuseKey = "Downloads/reuseConnections";
	const bool reuseConnections = ofxApp::get().settingExists(reuseKey) &&
		ofxApp::get().getBool(reuseKey, false);
	dlc.setConnectionReuse(reuseConnections);
	if(reuseConnections) ofLogNotice("ofxAppContent-" + ID) << "Asset download connection reuse enabled";
	dlc.setMaxConcurrentDownloads(numConcurrentDownloads);
	dlc.setSpeedLimit(speedLimitKBs);
	dlc.setCopyBufferSize(copyBufferSizeKb);
	dlc.setMaxRetries(maxDlRetries);
	dlc.setTimeOut(timeoutDownloads);
	dlc.setIdleTimeAfterEachDownload(idleTimeAfterEachDownload);
	dlc.setCredentials(downloaderCredentials.first, downloaderCredentials.second);
	dlc.setProxyConfiguration(downloaderProxyConfig);
	dlc.setChecksumType(checksumType);

	jsonParser.getHttp().setTimeOut(timeoutApiEndpoint);
	jsonParser.getHttp().setSpeedLimit(speedLimitKBs);
	jsonParser.getHttp().setCopyBufferSize(copyBufferSizeKb); //kb
	jsonParser.getHttp().setProxyConfiguration(apiEndpointProxyConfig);
	if(apiEndPointCredentials.first.size() || apiEndPointCredentials.second.size()){
		jsonParser.getHttp().setCredentials(apiEndPointCredentials.first, apiEndPointCredentials.second);
	}

	for(auto & h : customHeaders){
		jsonParser.getHttp().addCustomHttpHeader(h.first, h.second);
	}

	//subscribe to parsing events
	ofAddListener(jsonParser.eventJsonDownloaded, this, 	&ofxAppContent::onJsonDownloaded);
	ofAddListener(jsonParser.eventJsonDownloadFailed, this, &ofxAppContent::onJsonDownloadFailed);
	ofAddListener(jsonParser.eventJsonInitialCheckOK, this, &ofxAppContent::onJsonInitialCheckOK);
	ofAddListener(jsonParser.eventJsonParseFailed, this, 	&ofxAppContent::onJsonParseFailed);
	ofAddListener(jsonParser.eventAllObjectsParsed, this, 	&ofxAppContent::onJsonContentReady);
}


ofxAppContent::~ofxAppContent(){
	waitForThread(false);
	ofLogNotice("ofxAppContent-" + ID) << "~ofxAppContent";
}


void ofxAppContent::setNumThreads(int nThreads){
	numThreads = MAX(nThreads, 1);
}

void ofxAppContent::setMaxConcurrentDownloads(int nDownloads){
	dlc.setMaxConcurrentDownloads(nDownloads);
}

void ofxAppContent::setJsonDownloadURL(const std::string& newJsonURL, bool itsOfflineJson){
	if(itsOfflineJson){
		useOfflineJson = true;
		this->jsonURL_offline = newJsonURL;
		ofLogNotice("ofxAppContent-" + ID) << "updating the Offline JSON Content URL of " << ID << " to '" << newJsonURL << "' and setting to use offline";
	}else{
		ofLogNotice("ofxAppContent-" + ID) << "updating the LIVE JSON Content URL of " << ID << " to '" << newJsonURL << "' and setting to use online";
		useOfflineJson = false;
		this->jsonURL = newJsonURL;
	}
};


void ofxAppContent::fetchContent(){
	if(isReadyToFetchContent()){
		parsedObjects.clear(); //FIXME: here we are potentially leaking!
		runStageTimings.clear();
		runStartedAt = std::chrono::steady_clock::now();
		setState(ContentState::DOWNLOADING_JSON);
	}else{
		ofLogError("ofxAppContent-" + ID) << "Can't fetch content now!";
	}
}


void ofxAppContent::stopAllDownloads(){
	dlc.cancelAllDownloads();
}


void ofxAppContent::update(float dt){

	timeInState += ofGetLastFrameTime();
	jsonParser.update();
	dlc.update();
	assetChecker.update();

	switch(state){

		case ContentState::CATALOG_ASSETS:
			if(!isThreadRunning()){
				if(!assetCatalogError.empty()){
					for(auto object : parsedObjects) delete object;
					parsedObjects.clear();
					errorMessage = std::move(assetCatalogError);
					ofLogError("ofxAppContent-" + ID) << errorMessage;
					setState(ContentState::ASSET_CATALOG_FAILED);
				}else if(shouldSkipSha1Tests){
					setState(ContentState::SETUP_TEXTURED_OBJECTS);
				}else{
					setState(ContentState::CHECKING_ASSET_STATUS);
				}
			}
			break;

		case ContentState::REMOVING_EXPIRED_ASSETS:{
			if(!isThreadRunning()){
				ofLogNotice("ofxAppContent-" + ID) << "Finished Removing Expired assets.";
				setState(ContentState::DOWNLOADING_ASSETS);
			}
			}break;

		case ContentState::DOWNLOADING_ASSETS:
			if(!dlc.isBusy()){ //downloader finished!
				ofLogNotice("ofxAppContent-" + ID) << "Finished Asset downloads for \"" << ID << "\"!";
				setState(ContentState::FILTER_OBJECTS_WITH_BAD_ASSETS);
			}break;

		case ContentState::FILTER_OBJECTS_WITH_BAD_ASSETS:
			if(timeInState > (numIgnoredObjects > 0 ? assetErrorsScreenReportTimeSeconds : 0.0)){ //show this on screen for a sec if we are dropping objects
				setState(ContentState::SETUP_TEXTURED_OBJECTS);
			}
			break;

		case ContentState::SETUP_TEXTURED_OBJECTS:{
			constexpr uint64_t setupBudgetMicros = 10000;
			const auto deadline = ofGetElapsedTimeMicros() + setupBudgetMicros;
			while(numSetupTexuredObjects < parsedObjects.size()){
				contentCfg.setupTexturedObject(parsedObjects[numSetupTexuredObjects]);
				++numSetupTexuredObjects;
				if(ofGetElapsedTimeMicros() >= deadline) break;
			}
			if(numSetupTexuredObjects == parsedObjects.size()){
				setState(ContentState::FILTER_REJECTED_TEXTURED_OBJECTS);
			}
			}break;

		case ContentState::FILTER_REJECTED_TEXTURED_OBJECTS:{
			if(timeInState > (numIgnoredObjects > 0 ? assetErrorsScreenReportTimeSeconds : 0.0)){ //show this on screen for a sec if we are dropping objects
				setState(ContentState::JSON_CONTENT_READY);
			}
		}

		default: break;
	}
}


void ofxAppContent::threadedFunction(){

	#ifdef TARGET_WIN32
	#elif defined(TARGET_LINUX)
	pthread_setname_np(pthread_self(), string("ofxAppContent " + ID).c_str());
	#else
	pthread_setname_np(string("ofxAppContent " + ID).c_str());
	#endif

	switch (state){
		case ContentState::CATALOG_ASSETS:{
			try{
				catalogAssets();
			}catch(const std::exception & error){
				assetCatalogError = std::string("Asset cataloging failed: ") + error.what();
			}catch(...){
				assetCatalogError = "Asset cataloging failed with an unknown exception.";
			}
		}break;

		case ContentState::REMOVING_EXPIRED_ASSETS:{
			if(removeExpiredAssets() && expiredAssetCleanupIntervalDays > 0){
				recordExpiredAssetCleanup();
			}
		}break;

		default: break;
	}
	ofSleepMillis(45); 	//this is a shameful workaround to overcome the bug where too-short-lived threads cause expcetions on windows.
						//https://github.com/openframeworks/openFrameworks/issues/5262
						//content with no asset will create this condition.
						//FIXME: transition out of ofThread into std::thread/async.
}


void ofxAppContent::catalogAssets(){
	const auto numObjects = parsedObjects.size();
	if(numObjects == 0) return;
	const auto workerCount = contentCfg.parallelAssetCataloging ? std::min(numObjects, static_cast<size_t>(numThreads)) : 1;
	ofLogNotice("ofxAppContent-" + ID) << "Cataloging assets for " << numObjects << " objects with up to " << workerCount << " workers.";

	std::atomic<size_t> nextObject{0};
	auto catalogObjects = [&]{
		ofxApp::CatalogAssetsData data{nullptr, &contentCfg.userData, assetsLocationPath, assetDownloadPolicy, assetUsagePolicy};
		for(auto index = nextObject.fetch_add(1, std::memory_order_relaxed); index < numObjects;
			index = nextObject.fetch_add(1, std::memory_order_relaxed)){
			data.object = parsedObjects[index];
			contentCfg.defineObjectAssets(data);
			numCatalogedObjects.fetch_add(1, std::memory_order_relaxed);
		}
	};

	std::vector<std::future<void>> workers;
	workers.reserve(workerCount - 1);
	try{
		for(size_t i = 1; i < workerCount; ++i){
			workers.push_back(std::async(std::launch::async, catalogObjects));
		}
	}catch(const std::system_error & error){
		ofLogWarning("ofxAppContent-" + ID) << "Could not start all asset catalog workers: " << error.what();
	}
	catalogObjects();
	for(auto & worker : workers) worker.get();
}


bool ofxAppContent::removeExpiredAssets(){
	if(assetsLocationPath.empty() || !ofDirectory::doesDirectoryExist(assetsLocationPath)) return false;

	//accumulate all assets that should be in the filesystem
	//note all paths are turned to absolute
	std::unordered_set<string> allExpectedAssets;
	for(auto co : parsedObjects){
		auto assets = co->getAllAssetsInDB();
		for(auto & ad : assets){
			allExpectedAssets.insert(ofToDataPath(ad.relativePath, true));
		}
	}

	namespace fs = of::filesystem;
	auto forEachVisibleEntry = [](const fs::path & directory, const auto & visit){
		const auto scanPath = ofToDataPathFS(ofFilePath::getPathForDirectoryFS(directory));
		std::error_code error;
		const fs::directory_iterator entries(scanPath, error);
		if(error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory) return;
		if(error) throw fs::filesystem_error("list asset directory", scanPath, error);
		for(const auto & entry : entries){
			auto name = entry.path().filename();
			// ofDirectory uses the resolved basename for symlinks listed via an absolute path.
			if(entry.path().is_absolute() && fs::is_symlink(entry.symlink_status())){
				name = ofToDataPathFS(entry.path()).filename();
			}
			#ifndef TARGET_WIN32
				if(!name.empty() && name.native().front() == '.') continue;
			#endif
			visit(entry, directory / name);
		}
	};

	vector<string> expiredFiles;
	vector<string> emptyDirs;
	auto checkFile = [&](const fs::path & path){
		auto file = ofToDataPath(path, true);
		if(allExpectedAssets.find(file) == allExpectedAssets.end()){
			expiredFiles.push_back(std::move(file));
		}
	};

	try{
		forEachVisibleEntry(assetsLocationPath, [&](const fs::directory_entry & entry, const fs::path & path){
			if(!fs::is_directory(entry.status())){
				checkFile(path);
				return;
			}
			bool hasVisibleEntries = false;
			forEachVisibleEntry(path, [&](const fs::directory_entry &, const fs::path & child){
				hasVisibleEntries = true;
				checkFile(child);
			});
			if(!hasVisibleEntries){
				emptyDirs.push_back(ofToDataPath(path, true));
			}
		});
	}catch(const fs::filesystem_error & error){
		ofLogWarning("ofxAppContent-" + ID) << "Unable to scan assets for expiration: " << error.what();
		return false;
	}

	bool removedAll = true;
	for(const auto & dir : emptyDirs){
		ofLogWarning("ofxAppContent-" + ID) << "removing empty directory at \"" << ofToDataPath(dir) << "\"";
		if(!ofDirectory::removeDirectory(dir, true, false)) removedAll = false;
	}
	for(const auto & file : expiredFiles){
		ofLogWarning("ofxAppContent-" + ID) << "removing expired asset at \"" << ofToDataPath(file) << "\"";
		if(!ofFile::removeFile(file, false)) removedAll = false;
	}
	return removedAll;
}


void ofxAppContent::setShouldRemoveExpiredAssets(bool set){
	shouldRemoveExpiredAssets = set;
}


void ofxAppContent::setExpiredAssetCleanupIntervalDays(int days){
	expiredAssetCleanupIntervalDays = std::max(days, 0);
}


of::filesystem::path ofxAppContent::expiredAssetCleanupMarkerPath() const{
	return ofToDataPathFS(jsonDestinationDir, true) / "knownGood" / (ID + ".asset-cleanup");
}


bool ofxAppContent::isExpiredAssetCleanupDue(){
	if(!shouldRemoveExpiredAssets || assetsLocationPath.empty()) return false;
	if(expiredAssetCleanupIntervalDays == 0) return true;

	namespace fs = of::filesystem;
	std::error_code error;
	const auto lastCleanup = fs::last_write_time(expiredAssetCleanupMarkerPath(), error);
	if(error){
		if(error != std::errc::no_such_file_or_directory){
			ofLogWarning("ofxAppContent-" + ID) << "Unable to read the last asset cleanup time: " << error.message();
		}
		return true;
	}
	using Days = std::chrono::duration<double, std::ratio<86400>>;
	const auto ageDays = Days(fs::file_time_type::clock::now() - lastCleanup).count();
	if(ageDays < 0 || ageDays >= expiredAssetCleanupIntervalDays) return true;

	ofLogNotice("ofxAppContent-" + ID) << "Skipping expired asset removal. Next cleanup is due in "
		<< ofToString(expiredAssetCleanupIntervalDays - ageDays, 2) << " days.";
	return false;
}


void ofxAppContent::recordExpiredAssetCleanup(){
	namespace fs = of::filesystem;
	const auto path = expiredAssetCleanupMarkerPath();
	std::error_code error;
	fs::create_directories(path.parent_path(), error);
	if(!error){
		std::ofstream marker(path, std::ios::app);
		marker.close();
		if(marker) fs::last_write_time(path, fs::file_time_type::clock::now(), error);
		else error = std::make_error_code(std::errc::io_error);
	}
	if(error){
		ofLogWarning("ofxAppContent-" + ID) << "Unable to save the last asset cleanup time: " << error.message();
	}
}


void ofxAppContent::recordStageTiming(const std::string &name, std::chrono::steady_clock::time_point endTime){
	const auto seconds = std::chrono::duration<double>(endTime - stateStartedAt).count();
	runStageTimings.push_back({name, seconds});
	ofLogNotice("ofxAppContent-" + ID) << "Stage \"" << name << "\" took " << ofToString(seconds, 3) << " seconds";
}


void ofxAppContent::setState(ContentState s){

	const auto now = std::chrono::steady_clock::now();
	if(!isReadyToFetchContent()){
		recordStageTiming(getNameForState(state), now);
	}
	state = s;
	stateStartedAt = now;
	timeInState = 0;

	switch (s) {

		case ContentState::DOWNLOADING_JSON:{

			//start the download and parse process
			contentCfg.userData["jsonURL"] = jsonURL; //always use the live json URL for media download
			contentCfg.userData["jsonDestinationDir"] = jsonDestinationDir;
			jsonParser.downloadAndParse(getAdaptativeJsonUrl(),
										jsonDestinationDir,	//directory where to save
										numThreads,			//num threads
										contentCfg.pointToObjects,
										contentCfg.parseOneObject,
										contentCfg.userData
										);
			}
			break;

		case ContentState::CATALOG_ASSETS:
			assetCatalogError.clear();
			numCatalogedObjects.store(0, std::memory_order_relaxed);
			startThread();
			break;

		case ContentState::CHECKING_ASSET_STATUS:{
			//sadly we need to cast our objects to AssetHolder* objects to check them
			if (parsedObjects.size()) {
				vector<AssetHolder*> assetObjs;
				for (int i = 0; i < parsedObjects.size(); i++) {
					assetObjs.push_back(dynamic_cast<AssetHolder*>(parsedObjects[i]));
				}
				assetChecker.checkAssets(assetObjs, numThreads);
			} else {
				ofLogWarning("ofxAppContent-" + ID) << "There are ZERO parsed objects!";
				setState(ContentState::JSON_CONTENT_READY);
			}

			}break;

		case ContentState::REMOVING_EXPIRED_ASSETS:
			ofLogNotice("ofxAppContent-" + ID) << "Start expired asset removal phase.";
			startThread();
			break;

		case ContentState::DOWNLOADING_ASSETS:
			//fill in the list
			for(int i = 0; i < parsedObjects.size(); i++){
				parsedObjects[i]->downloadMissingAssets(dlc);
			}
			totalAssetsToDownload = dlc.getNumPendingDownloads();
			dlc.setNeedsChecksumMatchToSkipDownload(true);
			dlc.startDownloading();
			break;

		case ContentState::FILTER_OBJECTS_WITH_BAD_ASSETS:{

			int numObjectB4Filter = parsedObjects.size();

			if(!shouldSkipObjectTests){
				objectsWithBadAssets.clear();

				vector<int> badObjects;
				vector<std::string> badObjectsIds;

				for(int i = 0; i < parsedObjects.size(); i++){

					//do some asset integrity tests...
					bool allAssetsOK = parsedObjects[i]->areAllAssetsOK();
					bool needsAllAssetsToBeOk = objectUsagePolicy.allObjectAssetsAreOK;
					int numImgAssets = parsedObjects[i]->getAssetDescriptorsForType(ofxAssets::IMAGE).size();
					int numVideoAssets = parsedObjects[i]->getAssetDescriptorsForType(ofxAssets::VIDEO).size();
					int numAudioAssets = parsedObjects[i]->getAssetDescriptorsForType(ofxAssets::AUDIO).size();

					bool rejectObject = false;
					std::string rejectionReason;

					//apply all policy rules to decide if object is rejected or not
					if(needsAllAssetsToBeOk){
						if(!allAssetsOK){
							rejectObject = true;
							auto brokenAssets = parsedObjects[i]->getBrokenAssets();
							if(rejectionReason.size()) rejectionReason += " | ";
							rejectionReason += ofToString(brokenAssets.size()) + " Broken Asset(s)";
						}
					}

					if(numImgAssets < objectUsagePolicy.minNumberOfImageAssets){
						rejectObject = true;
						if(rejectionReason.size()) rejectionReason += " | ";
						rejectionReason += "Not Enough Images";
						ofLogError("ofxAppContent-" + ID) << "Rejecting Object '" << parsedObjects[i]->getObjectUUID()
							<< "' because doesnt have the min # of images! (" << numImgAssets << "/"
							<< objectUsagePolicy.minNumberOfImageAssets << ")" ;
					}

					if(numVideoAssets < objectUsagePolicy.minNumberOfVideoAssets){
						rejectObject = true;
						if(rejectionReason.size()) rejectionReason += " | ";
						rejectionReason += "Not Enough Videos";
						ofLogError("ofxAppContent-" + ID) << "Rejecting Object '" << parsedObjects[i]->getObjectUUID()
						<< "' because doesnt have the min # of Videos! (" << numVideoAssets << "/"
						<< objectUsagePolicy.minNumberOfVideoAssets << ")" ;
					}

					if(numAudioAssets < objectUsagePolicy.minNumberOfAudioAssets){
						rejectObject = true;
						if(rejectionReason.size()) rejectionReason += " | ";
						rejectionReason += "Not Enough AudioFiles";
						ofLogError("ofxAppContent-" + ID) << "Rejecting Object '" << parsedObjects[i]->getObjectUUID()
						<< "' because doesnt have the min # of Audio Files! (" << numAudioAssets << "/"
						<< objectUsagePolicy.minNumberOfAudioAssets << ")" ;
					}

					if (rejectObject){
						badObjects.push_back(i);
						badObjectsIds.push_back(parsedObjects[i]->getObjectUUID());
						objectsWithBadAssets += "Object '" + badObjectsIds.back() + "' : " + rejectionReason + "\n";
					}
				}

				for(int i = badObjects.size() - 1; i >= 0; i--){
					ofLogError("ofxAppContent-" + ID) << "Dropping object \"" << parsedObjects[i]->getObjectUUID() << "\"";
					delete parsedObjects[badObjects[i]];
					parsedObjects.erase(parsedObjects.begin() + badObjects[i]);
				}

				numIgnoredObjects += badObjects.size();
				objectsWithBadAssets = "\nRemoved " + ofToString(badObjects.size()) + " \"" + ID + "\" objects:\n\n" + objectsWithBadAssets + "\n\n" ;

			}else{
				ofLogWarning("ofxAppContent-" + ID) << "skipping Object Drop Policy Tests!! \"" << ID << "\"";
			}
			}break;
			
			
		case ContentState::SETUP_TEXTURED_OBJECTS:{
			numSetupTexuredObjects = 0;
			}break;


		case ContentState::FILTER_REJECTED_TEXTURED_OBJECTS:{
			int numObjectB4Filter = parsedObjects.size();

			vector<int> badObjects;
			vector<std::string> badObjectsIds;
			string log;

			for(int i = 0; i < numObjectB4Filter; i++){

				bool userRejectedObject = !parsedObjects[i]->isValid;

				if (userRejectedObject){
					badObjects.push_back(i);
					badObjectsIds.push_back(parsedObjects[i]->getObjectUUID());
					log += "Object '" + badObjectsIds.back() + "' : Rejected at Setup Textured Object stage - probably cant load img\n";
				}
			}

			for(int i = badObjects.size() - 1; i >= 0; i--){
				ofLogError("ofxAppContent-" + ID) << "Dropping object at setup Textured Object Stage \"" << parsedObjects[i]->getObjectUUID() << "\"";
				delete parsedObjects[badObjects[i]];
				parsedObjects.erase(parsedObjects.begin() + badObjects[i]);
			}

			numIgnoredObjects += badObjects.size();

			objectsWithBadAssets += "Setup Textured Object Statge\n\nRemoved " + ofToString(badObjects.size()) + " \"" + ID + "\" objects:\n\n" + log;

			if(numIgnoredObjects > 0){
				ofLogWarning("ofxAppContent-" + ID) << objectsWithBadAssets;
				ofLogWarning("ofxAppContent-" + ID) << "Removed a total of " << numIgnoredObjects << " objects for content type \"" << ID << "\" due to various rasons. Check 'logs/assetStatus.log' for more info.";
				auto a = ofxApp::get().analytics();
				if(a && a->isEnabled()){
					a->sendException("ofxApp - Content '" + ID + "' - rejected " + ofToString(numIgnoredObjects) + " objects.", false);
				}
			}
			float pct;
			if(numObjectB4Filter > 0){
				pct = 100.0f * numIgnoredObjects / float(numObjectB4Filter);
			}else{
				pct = 0.0f;
			}
			if(pct > 0.0f){
				ofLogWarning("ofxAppContent-" + ID) << "Ignored " << ofToString(pct,2) << "% of the objects defined in the \"" << ID << "\" JSON.";
			}

		}break;

		case ContentState::JSON_CONTENT_READY:{
			//keep the json as a good one
			ofFile jsonFile;
			jsonFile.open(jsonParser.getJsonLocalPath());
			std::string jsonPath = jsonParser.getJsonLocalPath();
			std::string dir = ofFilePath::getEnclosingDirectory(jsonPath);
			ofFilePath::createEnclosingDirectory(dir + "knownGood");
			std::string oldJsonPath = dir + "/knownGood/" + ID + ".json";

			//calc sha1 for the last konwn json, and the fresh one
			newJsonChecksum = ofxChecksum::calcSha1(jsonParser.getJsonLocalPath());
			if(ofFile::doesFileExist(oldJsonPath)){
				oldJsonChecksum = ofxChecksum::calcSha1(oldJsonPath);
			}

			//replace the old json with the fresh one
			jsonFile.moveTo(oldJsonPath, false, true);
			const auto finishedAt = std::chrono::steady_clock::now();
			recordStageTiming("SAVE_KNOWN_GOOD_JSON", finishedAt);
			totalDuration = std::chrono::duration<float>(finishedAt - runStartedAt).count();
			}break;

		default: break;
	}

	std::string info = "\"" + ID + "\" > " + getNameForState(state);
	if (shouldSkipSha1Tests) info += " - SKIPPING CHECKSUM TESTS!";
	ofNotifyEvent(eventStateChanged, info);
}


std::string ofxAppContent::getLastKnownGoodJsonPath(){
	std::string dir = ofFilePath::getEnclosingDirectory(jsonParser.getJsonLocalPath());
	return dir + "knownGood/" + ID + ".json";
}


std::string ofxAppContent::getStatus(){

	std::string r;
	switch (state) {
		case ContentState::DOWNLOADING_JSON: r = jsonParser.getHttp().drawableString(); break;
		case ContentState::JSON_DOWNLOAD_FAILED: r = errorMessage; break;
		case ContentState::CHECKING_JSON: r = jsonParser.getDrawableState(); break;
		case ContentState::PARSING_JSON: r = jsonParser.getDrawableState(); break;
		case ContentState::CATALOG_ASSETS: break;
		case ContentState::CHECKING_ASSET_STATUS: r = assetChecker.getDrawableState(); break;
		case ContentState::JSON_PARSE_FAILED: r = errorMessage; break;
		case ContentState::ASSET_CATALOG_FAILED: r = errorMessage; break;
		case ContentState::DOWNLOADING_ASSETS: r = dlc.getDrawableInfo(true, false); break;
		case ContentState::FILTER_OBJECTS_WITH_BAD_ASSETS: r = objectsWithBadAssets; break;
		case ContentState::SETUP_TEXTURED_OBJECTS: break;
		case ContentState::FILTER_REJECTED_TEXTURED_OBJECTS: r = objectsWithBadAssets; break;
		case ContentState::JSON_CONTENT_READY: r = "READY"; break;
		default: break;
	}
	return r;
}


float ofxAppContent::getPercentDone(){
	float p = -1.0f;
	switch (state) {
		case ContentState::DOWNLOADING_JSON: p = jsonParser.getHttp().getCurrentDownloadProgress(); break;
		case ContentState::CHECKING_JSON: p = -1.0; break;
		case ContentState::PARSING_JSON: p = jsonParser.getTotalProgress(); break;
		case ContentState::CATALOG_ASSETS:
			p = parsedObjects.empty() ? 1.0f : numCatalogedObjects.load(std::memory_order_relaxed) / float(parsedObjects.size());
			break;
		case ContentState::CHECKING_ASSET_STATUS: p = assetChecker.getProgress(); break;
		case ContentState::FILTER_OBJECTS_WITH_BAD_ASSETS: p = -1; break;
		case ContentState::SETUP_TEXTURED_OBJECTS:
			p = parsedObjects.empty() ? 1.0f : numSetupTexuredObjects / float(parsedObjects.size());
			break;
		case ContentState::DOWNLOADING_ASSETS:
			p = 1.0 - float(dlc.getNumPendingDownloads()) / totalAssetsToDownload;
			break;
		default: break;
	}
	return p;
}


bool ofxAppContent::isReadyToFetchContent(){
	return state == ContentState::IDLE || state == ContentState::JSON_CONTENT_READY || foundError();
}


bool ofxAppContent::foundError(){
	return	state == ContentState::JSON_DOWNLOAD_FAILED ||
			state == ContentState::JSON_PARSE_FAILED ||
			state == ContentState::ASSET_CATALOG_FAILED;
};


bool ofxAppContent::isContentReady(){
	return state == ContentState::JSON_CONTENT_READY;
};


// CALBACKS ////////////////////////////////////////////////////////////////////////////////////
#pragma mark Callbacks

void ofxAppContent::onJsonDownloaded(ofxSimpleHttpResponse & arg){
	ofLogNotice("ofxAppContent-" + ID) << "JSON download OK! \"" << getAdaptativeJsonUrl() << "\"";
	setState(ContentState::CHECKING_JSON);
	OFXAPP_REPORT("ofxAppJsonDownloadFailed", "JSON Download OK for '" + ID + "'! \"" + getAdaptativeJsonUrl() + "\"", 0);
}


void ofxAppContent::onJsonDownloadFailed(ofxSimpleHttpResponse & arg){
	ofLogError("ofxAppContent-" + ID) << "JSON download failed! \"" << getAdaptativeJsonUrl() << "\"";
	errorMessage = arg.reasonForStatus + " (" + arg.url + ")";
	OFXAPP_REPORT("ofxAppJsonDownloadFailed", "JSON Download Failed for '" + ID + "'! \"" + getAdaptativeJsonUrl() + "\"\nreason: " + arg.reasonForStatus , 2);
	setState(ContentState::JSON_DOWNLOAD_FAILED);
}


void ofxAppContent::onJsonInitialCheckOK(){
	ofLogNotice("ofxAppContent-" + ID) << "JSON Initial Check OK! \"" << getAdaptativeJsonUrl() << "\"";
	OFXAPP_REPORT("ofxAppJsonParseFailed", "JSON Parse OK '" + ID + "'! \"" + getAdaptativeJsonUrl() + "\"", 0);
	setState(ContentState::PARSING_JSON);
}


void ofxAppContent::onJsonParseFailed(){
	ofLogError("ofxAppContent-" + ID) << "JSON Parse Failed! \"" << getAdaptativeJsonUrl() << "\"";
	OFXAPP_REPORT("ofxAppJsonParseFailed", "JSON Parse Failed for '" + ID + "'! \"" + getAdaptativeJsonUrl() + "\"" , 2);
	errorMessage = "Json parse of \"" + getAdaptativeJsonUrl() + "\" failed!";
	setState(ContentState::JSON_PARSE_FAILED);
}


void ofxAppContent::onJsonContentReady(vector<ParsedObject*> &parsedObjects_){
	ofLogNotice("ofxAppContent-" + ID) << "JSON Content Ready! " << parsedObjects_.size() << " Objects received.";
	numIgnoredObjects += jsonParser.getNumEntriesInJson() - parsedObjects_.size();
	parsedObjects.reserve(parsedObjects_.size());
	for(auto o : parsedObjects_){
		//ContentObject * co = static_cast<ContentObject*>(o);
		ContentObject * co = (ContentObject*)(o);
		parsedObjects.push_back(co);
	}
	setState(ContentState::CATALOG_ASSETS);
}


std::string ofxAppContent::getAdaptativeJsonUrl(){
	return useOfflineJson ? jsonURL_offline : jsonURL;
}

void ofxAppContent::assetCheckFinished(){
	ofLogNotice("ofxAppContent-" + ID) << "Asset Check Finished!";
	if(isExpiredAssetCleanupDue()){
		setState(ContentState::REMOVING_EXPIRED_ASSETS);
	}else{
		setState(ContentState::DOWNLOADING_ASSETS);
	}
}


std::string ofxAppContent::getNameForState(ofxAppContent::ContentState state){

	switch (state) {
		case ContentState::IDLE: return "IDLE";
		case ContentState::DOWNLOADING_JSON: return "DOWNLOADING_JSON";
		case ContentState::JSON_DOWNLOAD_FAILED: return "JSON_DOWNLOAD_FAILED";
		case ContentState::CHECKING_JSON: return "CHECKING_JSON";
		case ContentState::JSON_PARSE_FAILED: return "JSON_PARSE_FAILED";
		case ContentState::PARSING_JSON: return "PARSING_JSON";
		case ContentState::CATALOG_ASSETS: return "CATALOG_ASSETS";
		case ContentState::ASSET_CATALOG_FAILED: return "ASSET_CATALOG_FAILED";
		case ContentState::CHECKING_ASSET_STATUS: return "CHECKING_ASSET_STATUS";
		case ContentState::REMOVING_EXPIRED_ASSETS: return "REMOVING_EXPIRED_ASSETS";
		case ContentState::DOWNLOADING_ASSETS: return "DOWNLOADING_ASSETS";
		case ContentState::FILTER_OBJECTS_WITH_BAD_ASSETS: return "FILTER_OBJECTS_WITH_BAD_ASSETS";
		case ContentState::SETUP_TEXTURED_OBJECTS: return "SETUP_TEXTURED_OBJECTS";
		case ContentState::FILTER_REJECTED_TEXTURED_OBJECTS: return "FILTER_REJECTED_TEXTURED_OBJECTS";
		case ContentState::JSON_CONTENT_READY: return "JSON_CONTENT_READY";
		default: break;
	}
	return "UNKNOWN STATE";
}
